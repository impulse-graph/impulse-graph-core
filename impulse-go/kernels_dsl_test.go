package impulse_test

import (
	"os"
	"path/filepath"
	"testing"

	impulse "github.com/impulse-graph/impulse-graph/go"
)

func buildTier2TestSnapshot(t *testing.T) (*impulse.Snapshot, func()) {
	t.Helper()
	tmpDir, err := os.MkdirTemp("", "impulse_go_tier2_*")
	if err != nil {
		t.Fatalf("failed to create temp dir: %v", err)
	}
	snapPath := filepath.Join(tmpDir, "tier2.imps")

	w, err := impulse.NewWriter(snapPath, 1)
	if err != nil {
		os.RemoveAll(tmpDir)
		t.Fatalf("NewWriter failed: %v", err)
	}
	defer w.Close()

	if err := w.AddDomain(0, impulse.KeyTypeInt32, "Node"); err != nil {
		t.Fatalf("AddDomain failed: %v", err)
	}
	if err := w.SetDomainNodeCount(0, 4); err != nil {
		t.Fatalf("SetDomainNodeCount failed: %v", err)
	}

	// Relation 0: NEXT — directed chain 0 -> 1 -> 2 -> 3
	if err := w.AddRelation(0, 0, impulse.EncRaw, 4, 3, 0, []uint32{0, 1, 2, 3, 3}, []uint32{1, 2, 3}); err != nil {
		t.Fatalf("AddRelation NEXT failed: %v", err)
	}
	if err := w.SetRelationName(0, "NEXT"); err != nil {
		t.Fatalf("SetRelationName NEXT failed: %v", err)
	}

	// Relation 1: UNDIR — symmetric triangle {0,1,2} + isolated node 3
	// Section features: CSR_SORTED|NO_SELF_LOOPS|SYMMETRIC = 0x3800
	if err := w.AddRelation(0, 0, impulse.EncRaw, 4, 6, 0x3800,
		[]uint32{0, 2, 4, 6, 6}, []uint32{1, 2, 0, 2, 0, 1}); err != nil {
		t.Fatalf("AddRelation UNDIR failed: %v", err)
	}
	if err := w.SetRelationName(1, "UNDIR"); err != nil {
		t.Fatalf("SetRelationName UNDIR failed: %v", err)
	}

	if err := w.Finalize(); err != nil {
		t.Fatalf("Finalize failed: %v", err)
	}

	snap, err := impulse.OpenSnapshot(snapPath)
	if err != nil {
		os.RemoveAll(tmpDir)
		t.Fatalf("OpenSnapshot failed: %v", err)
	}
	cleanup := func() {
		snap.Close()
		os.RemoveAll(tmpDir)
	}
	return snap, cleanup
}

func TestGraphKernelsAndDslParity(t *testing.T) {
	snap, cleanup := buildTier2TestSnapshot(t)
	defer cleanup()

	k := snap.Kernels()

	// 1. Triangles on symmetric triangle {0,1,2} => 1 global triangle
	tri, err := k.Triangles("UNDIR")
	if err != nil {
		t.Fatalf("Triangles failed: %v", err)
	}
	if tri != 1 {
		t.Fatalf("expected 1 triangle, got %d", tri)
	}

	// 2. CC on UNDIR: nodes 0,1,2 share component, node 3 is separate
	cc, err := k.CC("UNDIR")
	if err != nil {
		t.Fatalf("CC failed: %v", err)
	}
	if len(cc) != 4 || cc[0] != cc[1] || cc[1] != cc[2] || cc[2] == cc[3] {
		t.Fatalf("unexpected CC output: %v", cc)
	}

	// 3. BFS levels on NEXT from seed 0 => [0, 1, 2, 3]
	levels, err := k.BfsLevels("NEXT", []uint64{0}, 0)
	if err != nil {
		t.Fatalf("BfsLevels failed: %v", err)
	}
	if len(levels) != 4 || levels[0] != 0 || levels[1] != 1 || levels[2] != 2 || levels[3] != 3 {
		t.Fatalf("unexpected BfsLevels: %v", levels)
	}

	// 4. TopoSort on DAG NEXT
	topo, err := k.TopoSort("NEXT")
	if err != nil {
		t.Fatalf("TopoSort failed: %v", err)
	}
	if len(topo) != 4 {
		t.Fatalf("expected 4 topo ranks, got %d", len(topo))
	}

	// 5. PageRankPull on UNDIR
	pr, err := k.PageRankPull("UNDIR", 0.85, 10)
	if err != nil {
		t.Fatalf("PageRankPull failed: %v", err)
	}
	if len(pr) != 4 || pr[0] <= 0 {
		t.Fatalf("unexpected PageRankPull: %v", pr)
	}

	// 6. ImpLog transitive reachability on NEXT from node 0
	logWs, err := snap.ImpLog(".seed(0)\nreach(X, Y) :- NEXT(X, Y).\nreach(X, Z) :- reach(X, Y), NEXT(Y, Z).\n?- reach(0, Y).")
	if err != nil {
		t.Fatalf("ImpLog failed: %v", err)
	}
	defer logWs.Close()
	reached, err := logWs.OutputU64Slice(0)
	if err != nil {
		t.Fatalf("ImpLog OutputU64Slice failed: %v", err)
	}
	if len(reached) != 3 {
		t.Fatalf("expected 3 reachable nodes {1,2,3}, got %v", reached)
	}

	// 7. ImpScheme direct S-expression walk + collect
	scmWs, err := snap.ImpScm(`(query (let ((s (seed "Node" 0))) (collect :frontier-ids "out" (walk :fwd "NEXT" s :transitive+))))`)
	if err != nil {
		t.Fatalf("ImpScm failed: %v", err)
	}
	defer scmWs.Close()
	scmOut, err := scmWs.OutputU64Slice(0)
	if err != nil {
		t.Fatalf("ImpScm OutputU64Slice failed: %v", err)
	}
	if len(scmOut) != 3 {
		t.Fatalf("expected 3 ImpScm nodes {1,2,3}, got %v", scmOut)
	}

	// 8. ImpK direct script execution
	kWs, err := snap.ImpK(`d = bfs_levels("NEXT", [0])`)
	if err != nil {
		t.Fatalf("ImpK failed: %v", err)
	}
	defer kWs.Close()
	kLevels, err := kWs.OutputI64Slice(0)
	if err != nil {
		t.Fatalf("ImpK OutputI64Slice failed: %v", err)
	}
	if len(kLevels) != 4 || kLevels[3] != 3 {
		t.Fatalf("unexpected ImpK bfs_levels: %v", kLevels)
	}

	// 9. Error paths
	if _, err := impulse.CompileImpScm("(invalid", snap); err == nil {
		t.Fatal("expected error on malformed ImpScheme")
	}
	if _, err := impulse.CompileImpLog("not valid datalog", snap); err == nil {
		t.Fatal("expected error on malformed ImpLog")
	}
	if _, err := impulse.CompileImpScm("(seed \"Node\" 0)", nil); err == nil {
		t.Fatal("expected error on nil snapshot")
	}
}
