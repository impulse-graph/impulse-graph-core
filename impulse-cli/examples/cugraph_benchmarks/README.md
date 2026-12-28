# cuGraph Benchmark Reimplementations (ImpK v1 & ImpLog v1)

This directory contains runnable **ImpK v1** (`.impk`) and **ImpLog v1** (`.implog`) implementations of classic graph analytics algorithms targeting `ImpulseVM` v0.11 (`impOps`).

---

## 1. Runnable v0.11 Benchmark Scripts (15 Total)

| Benchmark Script | Category | Dialect | Target `impOps` v0.11 Opcodes |
| :--- | :--- | :--- | :--- |
| [`pagerank.impk`](pagerank.impk) | Centrality | `ImpK` | `OP_GRAPH_KERNEL.pagerank_pull` (`0x3B`), `OP_TOP_K` (`0x53`) |
| [`bfs.impk`](bfs.impk) | Traversal | `ImpK` | `OP_GRAPH_KERNEL.bfs_levels` (`0x3B`) |
| [`wcc.impk`](wcc.impk) | Components | `ImpK` | `OP_GRAPH_KERNEL.cc_afforest` (`0x3B`) |
| [`triangles.impk`](triangles.impk) | Community | `ImpK` | `OP_GRAPH_KERNEL.triangles` (`0x3B`) |
| [`sssp.impk`](sssp.impk) | Traversal | `ImpK` | `OP_GRAPH_KERNEL.sssp_delta` (`0x3B`) |
| [`hits.impk`](hits.impk) | Link Analysis | `ImpK` | `OP_VEC_INIT`, forward/reverse `OP_SPMV` (`0x34`), `OP_VEC_REDUCE`, `OP_LOOP_DECR` (`0x11`) |
| [`k_core.impk`](k_core.impk) | Cores | `ImpK` | `OP_GRAPH_KERNEL.kcore` (`0x3B`) |
| [`sample_neighbors.impk`](sample_neighbors.impk) | 1-Hop Neighborhood | `ImpK` | `OP_GRAPH_KERNEL.bfs_levels` (`0x3B`, `max_depth=1`) |
| [`authz_rebac.implog`](authz_rebac.implog) | ReBAC / Logic | `ImpLog` | `OP_WALK` (`0x30`, `:transitive*`), `OP_COLLECT` (`0x57`) |
| [`jaccard_similarity.impk`](jaccard_similarity.impk) | Similarity | `ImpK` | `OP_GRAPH_KERNEL.link_pred_jaccard` (`0x3B`) |
| [`cosine_similarity.impk`](cosine_similarity.impk) | Similarity | `ImpK` | `OP_VECTOR_ANN_SEARCH` (`0x69`), `OP_VECTOR_RERANK` (`0x6A`) |
| [`katz_centrality.impk`](katz_centrality.impk) | Centrality | `ImpK` | `OP_VEC_INIT`, `OP_SPMV` (`0x34`), `OP_VEC_MATH_ARITH` (`0x48`), `OP_LOOP_DECR` |
| [`eigenvector_centrality.impk`](eigenvector_centrality.impk) | Centrality | `ImpK` | `OP_VEC_INIT`, `OP_SPMV` (`0x34`), `OP_VEC_REDUCE`, `OP_VEC_MATH_ARITH`, `OP_LOOP_DECR` |
| [`mst.impk`](mst.impk) | Tree / Spanning | `ImpK` | `OP_GRAPH_KERNEL.msf_boruvka` (`0x3B`) |
| [`topological_sort.impk`](topological_sort.impk) | DAG Traversal | `ImpK` | `OP_GRAPH_KERNEL.topo_sort` (`0x3B`) |

---

## 2. Roadmap Specs & Proxies (`roadmap_pseudocode/`)

The following three files cover algorithms that require future VM primitives (PRNG neighbor sampling, Brandes dependency accumulation, and full iterative edge-triangle-support k-truss peeling; `k_truss.impk` is currently a per-node triangle-support proxy using `triangles_vec`):

- [`roadmap_pseudocode/betweenness_centrality.impk`](roadmap_pseudocode/betweenness_centrality.impk)
- [`roadmap_pseudocode/random_walks.impk`](roadmap_pseudocode/random_walks.impk)
- [`roadmap_pseudocode/k_truss.impk`](roadmap_pseudocode/k_truss.impk)
