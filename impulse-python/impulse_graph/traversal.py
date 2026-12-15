"""
High-Level Pythonic Fluent Graph Traversal & Multi-Lane SIMD API (`impulse_graph.traversal`).

Executes directly on ImpulseVM v0.11 (`VmWorkspace` + `compile_impscm` / `compile_multilane`)
over zero-copy mmap `.imps` snapshots.
"""

from typing import Any, Dict, List, Optional, Sequence, Set, Tuple, Union

import numpy as np

from . import vm

# Pre-defined canonical relation catalogs for standard sample schemas
BUILTIN_CATALOGS: Dict[str, Dict[str, int]] = {
    "social": {
        "FOLLOWS": 0,
        "LIKED": 1,
        "AUTHORED": 2,
    },
    "rbac": {
        "MEMBER_OF": 0,
        "INHERITS": 1,
        "GRANTS": 2,
        "CONTAINS": 3,
    },
}


def _escape_scm_str(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def _resolve_rel_meta(
    snapshot: Any,
    relation: Union[str, int],
    catalog: Dict[str, int],
) -> Tuple[int, str, dict]:
    """Resolve a relation name or integer ID into (rel_id, rel_name_in_snapshot, rel_info)."""
    if isinstance(relation, int):
        rel_id = relation
    elif relation in catalog:
        rel_id = catalog[relation]
    else:
        rel_id = None
        for idx in range(snapshot.relation_count()):
            info = snapshot.get_relation(idx)
            if info.get("name") == relation:
                rel_id = idx
                break
        if rel_id is None:
            for cat in BUILTIN_CATALOGS.values():
                if relation in cat:
                    rel_id = cat[relation]
                    break
        if rel_id is None:
            available = [
                snapshot.get_relation(i).get("name") or f"#{i}"
                for i in range(snapshot.relation_count())
            ]
            raise ValueError(
                f"Unknown relation '{relation}'. Available relations in snapshot: {available}"
            )

    info = snapshot.get_relation(rel_id)
    snap_name = info.get("name", "")
    return rel_id, snap_name, info


class Traversal:
    """
    Fluent domain-anchored graph traversal pipeline backed natively by ImpulseVM v0.11.

    Example:
        candidates = (
            snap.domain("Disease")
            .from_key("DOID:10652")
            .out("DaG").out("GpPW").in_("GpPW").in_("CbG")
            .to_key_list()
        )
    """

    def __init__(
        self,
        snapshot: Any,
        start_node: Optional[int] = None,
        start_nodes: Optional[Union[List[int], np.ndarray]] = None,
        all_nodes: bool = False,
        initial_domain: Optional[Any] = None,
        catalog: Optional[Union[str, Dict[str, int]]] = None,
    ):
        self._snapshot = snapshot
        self._start_node = int(start_node) if start_node is not None else 0
        self._start_nodes = (
            [int(x) for x in start_nodes] if start_nodes is not None else None
        )
        self._all_nodes = all_nodes

        if initial_domain is None:
            # Default to domain 0 on single-domain snapshots
            doms = snapshot.domains()
            if len(doms) == 1:
                initial_domain = snapshot.domain(0)
        self._initial_domain = initial_domain
        self._current_domain = initial_domain
        self._steps: List[Tuple[Any, ...]] = []

        auto_catalog = getattr(snapshot, "_auto_catalog", None)
        self._catalog: Dict[str, int] = (
            dict(auto_catalog) if isinstance(auto_catalog, dict) else {}
        )
        if isinstance(catalog, str):
            key = catalog.lower().replace("_catalog", "").replace(".imps", "")
            if key in BUILTIN_CATALOGS:
                self._catalog.update(BUILTIN_CATALOGS[key])
            else:
                raise ValueError(
                    f"Unknown catalog preset '{catalog}'. Available presets: {list(BUILTIN_CATALOGS.keys())}"
                )
        elif isinstance(catalog, dict):
            self._catalog.update(catalog)

    @property
    def current_domain(self) -> Optional[Any]:
        return self._current_domain

    def _resolve_rel(self, rel: Union[str, int]) -> Tuple[int, str, dict]:
        return _resolve_rel_meta(self._snapshot, rel, self._catalog)

    def _clone_with_step(self, step: Tuple[Any, ...], next_domain: Any) -> "Traversal":
        self._steps.append(step)
        self._current_domain = next_domain
        return self

    def out(
        self,
        relation: Union[str, int],
        filter_id: Optional[int] = None,
        predicate_id: Optional[int] = None,
    ) -> "Traversal":
        """Follow outgoing edge (forward CSR walk): (a)-[:rel]->(b)."""
        rel_id, rel_name, rel_info = self._resolve_rel(relation)
        next_dom = self._current_domain
        if self._current_domain is not None:
            src_dom = rel_info["src_domain_id"]
            tgt_dom = rel_info["tgt_domain_id"]
            cur_dom = self._current_domain.domain_id
            if src_dom != cur_dom:
                raise ValueError(
                    f"Cannot traverse relation '{relation}' (src domain {src_dom}) "
                    f"from current domain '{self._current_domain.domain_name}' (domain {cur_dom})"
                )
            next_dom = self._snapshot.domain(tgt_dom)
        return self._clone_with_step(("out", rel_id, rel_name, False), next_dom)

    def in_(self, relation: Union[str, int]) -> "Traversal":
        """Follow incoming edge (reverse CSC walk): (a)<-[:rel]-(b)."""
        rel_id, rel_name, rel_info = self._resolve_rel(relation)
        if not rel_info.get("has_csc", False):
            raise ValueError(
                f"Relation '{relation}' (id={rel_id}) does not include a reverse CSC index. "
                "Build the snapshot with include_csc=True to enable .in_()."
            )
        next_dom = self._current_domain
        if self._current_domain is not None:
            src_dom = rel_info["src_domain_id"]
            tgt_dom = rel_info["tgt_domain_id"]
            cur_dom = self._current_domain.domain_id
            if tgt_dom != cur_dom:
                raise ValueError(
                    f"Cannot traverse reverse relation '{relation}' (tgt domain {tgt_dom}) "
                    f"from current domain '{self._current_domain.domain_name}' (domain {cur_dom})"
                )
            next_dom = self._snapshot.domain(src_dom)
        return self._clone_with_step(("in_", rel_id, rel_name, False), next_dom)

    def both(self, relation: Union[str, int]) -> "Traversal":
        """Follow both outgoing and incoming edges on an endomorphic relation."""
        rel_id, rel_name, rel_info = self._resolve_rel(relation)
        if rel_info["src_domain_id"] != rel_info["tgt_domain_id"]:
            raise ValueError(
                f"both('{relation}') requires src_domain == tgt_domain."
            )
        if not rel_info.get("has_csc", False):
            raise ValueError(
                f"Relation '{relation}' (id={rel_id}) requires include_csc=True for .both()."
            )
        return self._clone_with_step(("both", rel_id, rel_name, False), self._current_domain)

    def repeat_until_stable(
        self,
        relation: Union[str, int],
        direction: str = "fwd",
        include_seeds: bool = True,
    ) -> "Traversal":
        """Bounded-memory transitive fixpoint closure (`:transitive*` or `:transitive+`)."""
        rel_id, rel_name, rel_info = self._resolve_rel(relation)
        if rel_info["src_domain_id"] != rel_info["tgt_domain_id"]:
            raise ValueError(
                f"repeat_until_stable('{relation}') requires an endomorphic relation "
                f"(src_domain={rel_info['src_domain_id']} != tgt_domain={rel_info['tgt_domain_id']})."
            )
        if direction not in ("fwd", "rev", "both"):
            raise ValueError(f"direction must be 'fwd', 'rev', or 'both'; got '{direction}'")
        if direction in ("rev", "both") and not rel_info.get("has_csc", False):
            raise ValueError(
                f"Relation '{relation}' requires include_csc=True for direction='{direction}'."
            )
        op = "out" if direction == "fwd" else ("in_" if direction == "rev" else "both")
        tag = ":transitive*" if include_seeds else ":transitive+"
        return self._clone_with_step((op, rel_id, rel_name, tag), self._current_domain)

    def filter_cel(self, expression: str) -> "Traversal":
        """Filter active frontier using a node attribute predicate expression."""
        self._steps.append(("filter_cel", expression))
        return self

    def filter(
        self,
        predicate: Optional[Union[str, int]] = None,
        *,
        cel: Optional[str] = None,
        prefix: Optional[str] = None,
        filter_id: Optional[int] = None,
    ) -> "Traversal":
        """Filter active frontier by attribute expression."""
        if cel is not None:
            return self.filter_cel(cel)
        if isinstance(predicate, str):
            return self.filter_cel(predicate)
        if prefix is not None:
            return self.filter_cel(f'startsWith(key, "{_escape_scm_str(prefix)}")')
        return self

    def to_impscm(self, seed_mode: str = "auto") -> str:
        """Lower this fluent traversal pipeline to ImpScheme v0.11 source."""
        if self._initial_domain is None:
            raise ValueError(
                "Domain context is required on multi-domain snapshots. "
                "Start traversals with snap.domain('<DomainName>').from_key(...) or .from_node(...)."
            )
        dom_name = _escape_scm_str(self._initial_domain.domain_name)

        if seed_mode == "auto":
            if self._all_nodes:
                seed_mode = "all"
            elif self._start_nodes is not None:
                seed_mode = "frontier"
            else:
                seed_mode = "single"

        params_decl = ""
        bindings: List[str] = []
        if seed_mode == "all":
            bindings.append(f'(f0 (domain-all "{dom_name}"))')
        elif seed_mode == "frontier":
            params_decl = f'  (param $seeds (frontier "{dom_name}"))\n'
            bindings.append("(f0 $seeds)")
        else:
            params_decl = f'  (param $seed (id "{dom_name}"))\n'
            bindings.append(f'(f0 (seed "{dom_name}" $seed))')

        cur = "f0"
        for idx, step in enumerate(self._steps, start=1):
            op = step[0]
            nxt = f"f{idx}"
            if op in ("out", "in_", "both"):
                _, _rel_id, rel_name, trans_tag = step
                dir_kw = ":fwd" if op == "out" else (":rev" if op == "in_" else ":both")
                esc_rel = _escape_scm_str(rel_name)
                if trans_tag:
                    bindings.append(f'({nxt} (walk {dir_kw} "{esc_rel}" {cur} {trans_tag}))')
                else:
                    bindings.append(f'({nxt} (walk {dir_kw} "{esc_rel}" {cur}))')
                cur = nxt
            elif op == "filter_cel":
                expr = step[1]
                bindings.append(f"({nxt} (node-filter {cur} {expr}))")
                cur = nxt
            else:
                raise NotImplementedError(f"Unsupported traversal step in v0.11: {op}")

        bind_str = "\n        ".join(bindings)
        return (
            "(query\n"
            f"{params_decl}"
            f"  (let ({bind_str})\n"
            f'    (collect :frontier-ids "reached" {cur})))'
        )

    def compile_program(self):
        """Compile this traversal into a reusable v0.11 CompiledProgram."""
        from . import compile_impscm

        return compile_impscm(self.to_impscm(), snapshot=self._snapshot)

    def to_list(
        self,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
        scratch_bytes: int = 8 * 1024 * 1024,
    ) -> List[int]:
        """Execute traversal natively on ImpulseVM v0.11 and return matching dense node IDs."""
        from . import compile_impscm

        if self._all_nodes:
            prog = compile_impscm(self.to_impscm("all"), snapshot=self._snapshot)
            out = prog.execute(self._snapshot, params={}, scratch_bytes=scratch_bytes)
        elif self._start_nodes is not None and start_node is None:
            if len(self._start_nodes) == 0:
                return []
            prog = compile_impscm(self.to_impscm("frontier"), snapshot=self._snapshot)
            out = prog.execute(
                self._snapshot,
                params={"seeds": self._start_nodes},
                scratch_bytes=scratch_bytes,
            )
        else:
            seed = self._start_node if start_node is None else int(start_node)
            prog = compile_impscm(self.to_impscm("single"), snapshot=self._snapshot)
            out = prog.execute(
                self._snapshot, params={"seed": seed}, scratch_bytes=scratch_bytes
            )
        return [int(x) for x in out.get("reached", [])]

    def execute(
        self,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
    ) -> List[int]:
        """Alias for to_list()."""
        return self.to_list(start_node=start_node, ctx=ctx, state=state)

    def to_numpy(self, start_node: Optional[int] = None) -> np.ndarray:
        """Execute traversal and return matching dense node IDs as a uint32 NumPy array."""
        return np.asarray(self.to_list(start_node=start_node), dtype=np.uint32)

    def to_set(
        self,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
    ) -> Set[int]:
        """Execute traversal and return set of matching dense node IDs."""
        return set(self.to_list(start_node=start_node, ctx=ctx, state=state))

    def to_key_list(
        self,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
    ) -> List[str]:
        """Execute traversal and resolve target dense IDs to domain string keys."""
        nodes = self.to_list(start_node=start_node, ctx=ctx, state=state)
        if self._current_domain is not None:
            return [self._current_domain.to_key(nid) for nid in nodes]
        return [str(nid) for nid in nodes]

    def to_key_set(
        self,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
    ) -> Set[str]:
        """Execute traversal and resolve target dense IDs to unique domain string keys."""
        return set(self.to_key_list(start_node=start_node, ctx=ctx, state=state))

    def count(
        self,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
    ) -> int:
        """Execute traversal and return cardinality of the reached frontier."""
        return len(self.to_list(start_node=start_node, ctx=ctx, state=state))

    def contains(
        self,
        target_node: int,
        start_node: Optional[int] = None,
        ctx: Optional[Any] = None,
        state: Optional[Any] = None,
    ) -> bool:
        """Return True if target_node is in the reached frontier."""
        return int(target_node) in self.to_set(start_node=start_node, ctx=ctx, state=state)

    def to_impas(self) -> str:
        """Return the ImpScheme v0.11 IR for this traversal."""
        return self.to_impscm()

    def disassemble(self) -> str:
        """Alias for to_impas()."""
        return self.to_impas()


class MultiLaneTraversal:
    """
    Bit-sliced multi-lane SIMD traversal pipeline (up to 64 concurrent scenarios per pass)
    backed natively by ImpulseVM v0.11 opcodes 0x60..0x66 (`OP_LANE_*`).

    Example:
        hits = (
            snap.domain("Gene")
            .multi_lane()
            .from_keys(["BRCA1", "BRCA2", "EGFR", "MYC", "KRAS", "PIK3CA", "BRAF", "ERBB2",
                        "KCNH2_SAFE", "SCN5A_SAFE"])
            .out("GiG")
            .in_("CbG")
            .must_hit_at_least(5, ["BRCA1", "BRCA2", "EGFR", "MYC", "KRAS", "PIK3CA", "BRAF", "ERBB2"])
            .must_avoid_all(["KCNH2_SAFE", "SCN5A_SAFE"])
            .to_key_list()
        )
    """

    def __init__(self, snapshot: Any, initial_domain: Any):
        self._snapshot = snapshot
        self._initial_domain = initial_domain
        self._current_domain = initial_domain
        auto_catalog = getattr(snapshot, "_auto_catalog", None)
        self._catalog: Dict[str, int] = (
            dict(auto_catalog) if isinstance(auto_catalog, dict) else {}
        )
        self._mode: Optional[str] = None
        self._seed_ids: List[int] = []
        self._group_lanes: List[int] = []
        self._key_to_lane: Dict[str, int] = {}
        self._num_lanes: int = 0
        self._steps: List[dict] = []
        self._extra_masks: List[Tuple[int, int]] = []
        self._next_mask_param_id: int = 4
        self._min_quorum: int = 1
        self._req_mask: Optional[int] = None
        self._avoid_mask: Optional[int] = None
        self._extract_lane_idx: int = -1
        self._reduce_and: bool = False

    @property
    def current_domain(self) -> Any:
        return self._current_domain

    def from_seeds(self, node_ids: Sequence[int]) -> "MultiLaneTraversal":
        """Assign each dense node ID to its own bit lane (0 .. len(node_ids)-1, max 64)."""
        ids = [int(x) for x in node_ids]
        if len(ids) == 0:
            raise ValueError("from_seeds() requires at least 1 seed node.")
        if len(ids) > 64:
            raise ValueError(
                f"Hardware multi-lane width supports at most 64 lanes per pass (got {len(ids)})."
            )
        self._mode = "seeds"
        self._seed_ids = ids
        self._num_lanes = len(ids)
        return self

    def from_keys(self, keys: Sequence[str]) -> "MultiLaneTraversal":
        """Resolve domain string keys and assign each key to its own bit lane (max 64)."""
        if len(keys) > 64:
            raise ValueError(
                f"Hardware multi-lane width supports at most 64 lanes per pass (got {len(keys)})."
            )
        ids = [self._initial_domain.to_dense_id(k) for k in keys]
        self._key_to_lane = {k: idx for idx, k in enumerate(keys)}
        return self.from_seeds(ids)

    def from_groups(
        self,
        node_ids: Sequence[int],
        lane_ids: Sequence[int],
    ) -> "MultiLaneTraversal":
        """Assign multiple seed nodes to shared group lanes (e.g., 64 cell cohorts)."""
        nids = [int(x) for x in node_ids]
        lids = [int(x) for x in lane_ids]
        if len(nids) != len(lids) or len(nids) == 0:
            raise ValueError("from_groups() requires non-empty equal-length node_ids and lane_ids.")
        max_lane = max(lids)
        if min(lids) < 0 or max_lane >= 64:
            raise ValueError(f"Lane IDs must be in [0, 63]; got [{min(lids)}, {max_lane}].")
        self._mode = "groups"
        self._seed_ids = nids
        self._group_lanes = lids
        self._num_lanes = max_lane + 1
        return self

    def from_key_groups(
        self,
        key_lane_pairs: Sequence[Tuple[str, int]],
    ) -> "MultiLaneTraversal":
        """Assign (domain_key, lane_id) pairs into grouped multi-lane frontier."""
        nids = [self._initial_domain.to_dense_id(k) for k, _ in key_lane_pairs]
        lids = [int(l) for _, l in key_lane_pairs]
        return self.from_groups(nids, lids)

    def _subset_to_mask(self, subset: Sequence[Union[int, str]]) -> int:
        mask = 0
        for item in subset:
            if isinstance(item, int):
                lane = item
            elif item in self._key_to_lane:
                lane = self._key_to_lane[item]
            else:
                raise KeyError(
                    f"Key '{item}' was not seeded via from_keys(). "
                    f"Known keys: {list(self._key_to_lane.keys())}"
                )
            if lane < 0 or lane >= 64:
                raise ValueError(f"Lane index out of range [0, 63]: {lane}")
            mask |= 1 << lane
        return mask

    def out(self, relation: Union[str, int]) -> "MultiLaneTraversal":
        """Single-pass bit-sliced forward CSR walk across all active lanes (`OP_LANE_WALK`)."""
        rel_id, _, rel_info = _resolve_rel_meta(self._snapshot, relation, self._catalog)
        if rel_info["src_domain_id"] != self._current_domain.domain_id:
            raise ValueError(
                f"Cannot walk '{relation}' (src domain {rel_info['src_domain_id']}) "
                f"from domain '{self._current_domain.domain_name}' ({self._current_domain.domain_id})"
            )
        self._steps.append({"op": "walk", "rel_id": rel_id, "dir": "fwd", "fixpoint": False})
        self._current_domain = self._snapshot.domain(rel_info["tgt_domain_id"])
        return self

    def in_(self, relation: Union[str, int]) -> "MultiLaneTraversal":
        """Single-pass bit-sliced reverse CSC walk across all active lanes (`OP_LANE_WALK`)."""
        rel_id, _, rel_info = _resolve_rel_meta(self._snapshot, relation, self._catalog)
        if not rel_info.get("has_csc", False):
            raise ValueError(
                f"Relation '{relation}' (id={rel_id}) requires include_csc=True for .in_()."
            )
        if rel_info["tgt_domain_id"] != self._current_domain.domain_id:
            raise ValueError(
                f"Cannot reverse-walk '{relation}' (tgt domain {rel_info['tgt_domain_id']}) "
                f"from domain '{self._current_domain.domain_name}' ({self._current_domain.domain_id})"
            )
        self._steps.append({"op": "walk", "rel_id": rel_id, "dir": "rev", "fixpoint": False})
        self._current_domain = self._snapshot.domain(rel_info["src_domain_id"])
        return self

    def both(self, relation: Union[str, int]) -> "MultiLaneTraversal":
        """Single-pass bidirectional multi-lane walk on an endomorphic relation."""
        rel_id, _, rel_info = _resolve_rel_meta(self._snapshot, relation, self._catalog)
        if rel_info["src_domain_id"] != rel_info["tgt_domain_id"]:
            raise ValueError(f"both('{relation}') requires src_domain == tgt_domain.")
        if not rel_info.get("has_csc", False):
            raise ValueError(f"Relation '{relation}' requires include_csc=True for .both().")
        self._steps.append({"op": "walk", "rel_id": rel_id, "dir": "both", "fixpoint": False})
        return self

    def repeat_until_stable(
        self,
        relation: Union[str, int],
        direction: str = "fwd",
    ) -> "MultiLaneTraversal":
        """Single-pass bit-sliced multi-lane fixpoint closure across all active lanes."""
        rel_id, _, rel_info = _resolve_rel_meta(self._snapshot, relation, self._catalog)
        if rel_info["src_domain_id"] != rel_info["tgt_domain_id"]:
            raise ValueError(f"repeat_until_stable('{relation}') requires src_domain == tgt_domain.")
        if direction not in ("fwd", "rev", "both"):
            raise ValueError(f"direction must be 'fwd', 'rev', or 'both'; got '{direction}'")
        if direction in ("rev", "both") and not rel_info.get("has_csc", False):
            raise ValueError(f"Relation '{relation}' requires include_csc=True for direction='{direction}'.")
        self._steps.append({"op": "walk", "rel_id": rel_id, "dir": direction, "fixpoint": True})
        return self

    def keep_lanes(self, lanes_or_mask: Union[int, Sequence[Union[int, str]]]) -> "MultiLaneTraversal":
        """Keep only the specified lane bitmask (`OP_LANE_BITWISE.keep_mask`)."""
        mask = lanes_or_mask if isinstance(lanes_or_mask, int) else self._subset_to_mask(lanes_or_mask)
        pid = self._next_mask_param_id
        self._next_mask_param_id += 1
        self._extra_masks.append((pid, mask))
        self._steps.append({"op": "keep_mask", "param_id": pid})
        return self

    def prune_lanes(self, lanes_or_mask: Union[int, Sequence[Union[int, str]]]) -> "MultiLaneTraversal":
        """Clear the specified lane bitmask (`OP_LANE_BITWISE.prune_mask`)."""
        mask = lanes_or_mask if isinstance(lanes_or_mask, int) else self._subset_to_mask(lanes_or_mask)
        pid = self._next_mask_param_id
        self._next_mask_param_id += 1
        self._extra_masks.append((pid, mask))
        self._steps.append({"op": "prune_mask", "param_id": pid})
        return self

    def must_hit_at_least(
        self,
        min_k: int,
        subset: Optional[Sequence[Union[int, str]]] = None,
    ) -> "MultiLaneTraversal":
        """Require hardware popcount >= min_k over all lanes (or the specified subset of keys/lanes)."""
        if min_k < 1:
            raise ValueError("min_k must be >= 1")
        self._min_quorum = int(min_k)
        if subset is not None:
            self._req_mask = self._subset_to_mask(subset)
        return self

    def must_avoid_all(
        self,
        subset: Sequence[Union[int, str]],
    ) -> "MultiLaneTraversal":
        """Exclude any node reached by ANY lane in subset (e.g. safety/contraindication genes)."""
        mask = self._subset_to_mask(subset)
        self._avoid_mask = mask if self._avoid_mask is None else (self._avoid_mask | mask)
        return self

    def all_lanes_hit(
        self,
        subset: Optional[Sequence[Union[int, str]]] = None,
    ) -> "MultiLaneTraversal":
        """Keep only nodes reached by EVERY active lane (or every lane in subset) (`OP_LANE_REDUCE_AND`)."""
        self._reduce_and = True
        if subset is not None:
            self._req_mask = self._subset_to_mask(subset)
        return self

    def extract_lane(self, lane_or_key: Union[int, str]) -> "MultiLaneTraversal":
        """Extract the 1-bit reachable frontier of a single lane (`OP_LANE_BITWISE.extract_lane`)."""
        if isinstance(lane_or_key, int):
            self._extract_lane_idx = lane_or_key
        elif lane_or_key in self._key_to_lane:
            self._extract_lane_idx = self._key_to_lane[lane_or_key]
        else:
            raise KeyError(f"Unknown lane key '{lane_or_key}'")
        return self

    def to_list(self, scratch_bytes: int = 16 * 1024 * 1024) -> List[int]:
        """Execute the multi-lane pipeline natively on ImpulseVM v0.11 and return matching dense IDs."""
        from . import _impulse_native

        if self._mode is None:
            raise ValueError("Call from_seeds(), from_keys(), or from_groups() before collecting.")

        impb = _impulse_native.compile_multilane(
            self._initial_domain.domain_id,
            self._mode,
            self._steps,
            self._min_quorum,
            self._req_mask is not None,
            self._avoid_mask is not None,
            self._extract_lane_idx,
            self._reduce_and,
        )

        # Bindings: kind=8 (VEC_U64), kind=2 (SCALAR_U64)
        bindings: List[dict] = [{"param_id": 0, "kind": 8, "values": self._seed_ids}]
        if self._mode == "groups":
            bindings.append({"param_id": 1, "kind": 8, "values": self._group_lanes})
        if self._req_mask is not None:
            bindings.append({"param_id": 2, "kind": 2, "scalar_bits": int(self._req_mask)})
        if self._avoid_mask is not None:
            bindings.append({"param_id": 3, "kind": 2, "scalar_bits": int(self._avoid_mask)})
        for pid, mask in self._extra_masks:
            bindings.append({"param_id": pid, "kind": 2, "scalar_bits": int(mask)})

        with _impulse_native.VmWorkspace(scratch_bytes) as ws:
            rc = ws.execute_params(impb, self._snapshot._native, bindings)
            if rc != int(_impulse_native.VmStatus.OK):
                raise RuntimeError(f"ImpulseVM multi-lane execution failed with status={rc}")
            raw_out = ws.get_output(0)
            return [int(x) for x in raw_out.get("data", [])]

    def to_numpy(self, scratch_bytes: int = 16 * 1024 * 1024) -> np.ndarray:
        """Execute and return matching dense node IDs as a uint32 NumPy array."""
        return np.asarray(self.to_list(scratch_bytes=scratch_bytes), dtype=np.uint32)

    def to_set(self, scratch_bytes: int = 16 * 1024 * 1024) -> Set[int]:
        """Execute and return matching dense node IDs as a set."""
        return set(self.to_list(scratch_bytes=scratch_bytes))

    def to_key_list(self, scratch_bytes: int = 16 * 1024 * 1024) -> List[str]:
        """Execute and resolve matching dense node IDs to target domain string keys."""
        nodes = self.to_list(scratch_bytes=scratch_bytes)
        return [self._current_domain.to_key(nid) for nid in nodes]

    def to_key_set(self, scratch_bytes: int = 16 * 1024 * 1024) -> Set[str]:
        """Execute and resolve matching dense node IDs to unique target domain string keys."""
        return set(self.to_key_list(scratch_bytes=scratch_bytes))

    def count(self, scratch_bytes: int = 16 * 1024 * 1024) -> int:
        """Execute and return count of matching target nodes."""
        return len(self.to_list(scratch_bytes=scratch_bytes))
