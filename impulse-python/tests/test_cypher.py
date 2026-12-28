"""Native C++ FFI openCypher parity & hardening tests (core#192 — legacy regex cypher.py removed)."""

import os
import tempfile
from pathlib import Path

import numpy as np
import pytest

import impulse_graph
from impulse_graph import CompiledProgram, Snapshot, Writer, compile_cypher


@pytest.fixture
def cypher_snapshot():
    """
    Synthetic multi-domain graph for Cypher FFI parity testing:
    Domain 0: Disease (node 0)
    Domain 1: Gene (nodes 0, 1, 2) with f64 attr 'score' = [2.5, 10.0, 20.0]
    Domain 2: Compound (node 0)

    Rel 0: DaG (Disease -> Gene): 0 -> [0, 1]
    Rel 1: GbC (Gene -> Compound): 0 -> [0], 1 -> [], 2 -> []
    Rel 2: NEXT (Gene -> Gene): 0 -> [1], 1 -> [2], 2 -> []
    """
    with tempfile.TemporaryDirectory() as tmpdir:
        snap_path = os.path.join(tmpdir, "cypher_test.imps")
        with Writer(snap_path) as w:
            w.add_domain(0, 1, "Disease")
            w.set_domain_node_count(0, 1)
            w.add_domain(1, 1, "Gene")
            w.set_domain_node_count(1, 3)
            w.add_domain(2, 1, "Compound")
            w.set_domain_node_count(2, 1)

            w.add_relation(0, 1, 0, 1, 2, 0, [0, 2], [0, 1])
            w.add_relation(1, 1, 0, 3, 2, 0, [0, 1, 2, 2], [1, 2])
            w.add_relation(1, 2, 0, 3, 1, 0, [0, 1, 1, 1], [0])

            w.add_domain_attribute_decimal64(1, "score", 10, 2, [250, 1000, 2000])
            w.set_metadata("relation.0.name", "DaG")
            w.set_metadata("relation.1.name", "NEXT")
            w.set_metadata("relation.2.name", "GbC")
            w.finalize()
        yield snap_path


def test_legacy_regex_cypher_module_removed():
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


def test_cypher_where_numeric_filter_and_aggregations(cypher_snapshot):
    from decimal import Decimal

    with Snapshot(cypher_snapshot) as snap:
        high = snap.cypher(
            "MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = 0 AND g.score > CAST('5.00' AS DECIMAL(10, 2)) RETURN g"
        )
        assert high == [1]

        s = snap.cypher("MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = 0 RETURN sum(g.score)")
        assert s == Decimal("12.50")

        mn = snap.cypher("MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = 0 RETURN min(g.score)")
        mx = snap.cypher("MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = 0 RETURN max(g.score)")
        assert mn == Decimal("2.50")
        assert mx == Decimal("10.00")


def test_cypher_transitive_walk(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        reached = snap.cypher("MATCH (g:Gene)-[:NEXT*]->(t:Gene) WHERE g.id = 0 RETURN t")
        assert set(reached) == {1, 2}


def test_cypher_key_lookup_where_name_rewrite(cypher_snapshot, monkeypatch):
    with Snapshot(cypher_snapshot) as snap:
        seen = {}

        def fake_resolve(domain_id: int, key: str) -> int:
            seen["domain_id"] = domain_id
            seen["key"] = key
            return 0

        monkeypatch.setattr(snap, "resolve_dense_id", fake_resolve)
        res = snap.cypher("MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.name = 'D0' RETURN g")
        assert seen == {"domain_id": 0, "key": "D0"}
        assert set(res) == {0, 1}


def test_cypher_error_paths(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        with pytest.raises(RuntimeError):
            snap.imp_cypher("MATCH (d:Disease)-[:NO_SUCH_REL]->(g:Gene) WHERE d.id = 0 RETURN g")
        with pytest.raises(RuntimeError):
            snap.imp_cypher("MATCH (x:NoSuchDomain)-[:DaG]->(g:Gene) WHERE x.id = 0 RETURN g")
        with pytest.raises(RuntimeError):
            snap.imp_cypher("NOT VALID CYPHER")


def test_top_level_compile_cypher_parity(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        q = "MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = $src RETURN g"
        p1 = compile_cypher(q, snapshot=snap)
        p2 = snap.compile_cypher(q)
        assert p1.execute(snap, params={"src": 0}) == p2.execute(snap, params={"src": 0}) == {"result": [0, 1]}
