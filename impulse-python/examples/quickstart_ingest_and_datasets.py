#!/usr/bin/env python3
"""
Impulse Graph Engine — Researcher Quickstart (~10-line Ingest + imp_cypher + impulse-datasets)

Shows how to build a zero-copy `.imps` snapshot from NetworkX / CSV / Parquet or open a
pre-built snapshot from `impulse-datasets`, then query it via native C++ FFI `snap.imp_cypher()`.
"""

from pathlib import Path
import tempfile

import impulse_graph as ig


def quickstart_from_networkx(out_path: Path) -> None:
    import networkx as nx

    g = nx.DiGraph()
    g.add_edges_from([(0, 1), (1, 2), (2, 3), (0, 3)])
    ig.Writer.from_networkx(str(out_path), g)

    with ig.Snapshot(str(out_path)) as snap:
        res = snap.imp_cypher(
            "MATCH (u)-[:LINKS]->(v) WHERE id(u) = 0 RETURN v",
            catalog={"LINKS": 0},
        )
        print("NetworkX 1-hop neighbors of 0:", res)


def quickstart_from_csv_or_parquet(edges_path: Path, out_path: Path) -> None:
    import pandas as pd

    df = (
        pd.read_parquet(edges_path)
        if edges_path.suffix == ".parquet"
        else pd.read_csv(edges_path)
    )
    ig.Writer.from_dataframe(str(out_path), df, src_col="src", dst_col="dst")

    with ig.Snapshot(str(out_path)) as snap:
        cnt = snap.cypher(
            "MATCH (a)-[:CITES]->(b) WHERE id(a) = 0 RETURN count(b)",
            catalog={"CITES": 0},
        )
        print("Out-degree of paper 0:", cnt)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "toy.imps"
        try:
            quickstart_from_networkx(p)
        except ImportError:
            # Minimal zero-dependency fallback when networkx is not installed
            with ig.Writer(str(p)) as w:
                w.add_domain(0, 1, "Node")
                w.set_domain_node_count(0, 4)
                w.add_relation(0, 0, 0, 4, 4, 0, [0, 2, 3, 4, 4], [1, 3, 2, 3])
                w.set_metadata("relation.0.name", "LINKS")
                w.finalize()
            with ig.Snapshot(str(p)) as snap:
                print("Neighbors of 0:", snap.imp_cypher("MATCH (u)-[:LINKS]->(v) WHERE id(u) = 0 RETURN v"))
