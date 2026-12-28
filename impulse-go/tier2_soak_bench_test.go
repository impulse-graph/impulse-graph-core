package impulse_test

import (
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"

	impulse "github.com/impulse-graph/impulse-graph/go"
)

func buildRichE2ESnapshot(t testing.TB) (string, *impulse.Snapshot, func()) {
	t.Helper()
	tmpDir, err := os.MkdirTemp("", "impulse_go_e2e_*")
	if err != nil {
		t.Fatalf("MkdirTemp failed: %v", err)
	}
	path := filepath.Join(tmpDir, "e2e_v11.imps")

	w, err := impulse.NewWriter(path, 1)
	if err != nil {
		os.RemoveAll(tmpDir)
		t.Fatalf("NewWriter failed: %v", err)
	}
	defer w.Close()

	// Domain 0: User (6 nodes) with INT32 "age": [18, 25, 30, 19, 42, 50]
	if err := w.AddDomain(0, impulse.KeyTypeInt32, "User"); err != nil {
		t.Fatalf("AddDomain User: %v", err)
	}
	if err := w.SetDomainNodeCount(0, 6); err != nil {
		t.Fatalf("SetDomainNodeCount User: %v", err)
	}
	if err := w.AddDomainAttributeInt32(0, "age", []int32{18, 25, 30, 19, 42, 50}); err != nil {
		t.Fatalf("AddDomainAttributeInt32 age: %v", err)
	}

	// Domain 1: Item (4 nodes)
	if err := w.AddDomain(1, impulse.KeyTypeInt32, "Item"); err != nil {
		t.Fatalf("AddDomain Item: %v", err)
	}
	if err := w.SetDomainNodeCount(1, 4); err != nil {
		t.Fatalf("SetDomainNodeCount Item: %v", err)
	}

	// Rel 0: FOLLOWS (User -> User): 0->1, 0->2, 1->3, 2->4, 4->5
	if err := w.AddRelation(0, 0, impulse.EncRaw, 6, 5, 0,
		[]uint32{0, 2, 3, 4, 4, 5, 5}, []uint32{1, 2, 3, 4, 5}); err != nil {
		t.Fatalf("AddRelation FOLLOWS: %v", err)
	}
	if err := w.SetRelationName(0, "FOLLOWS"); err != nil {
		t.Fatalf("SetRelationName FOLLOWS: %v", err)
	}

	// Rel 1: BOUGHT (User -> Item): 0->0, 1->1, 2->2, 4->3
	if err := w.AddRelation(0, 1, impulse.EncRaw, 6, 4, 0,
		[]uint32{0, 1, 2, 3, 3, 4, 4}, []uint32{0, 1, 2, 3}); err != nil {
		t.Fatalf("AddRelation BOUGHT: %v", err)
	}
	if err := w.SetRelationName(1, "BOUGHT"); err != nil {
		t.Fatalf("SetRelationName BOUGHT: %v", err)
	}

	// Rel 2: UNDIR (User -> User, SIMPLE_UNDIRECTED triangle {0,1,2})
	if err := w.AddRelation(0, 0, impulse.EncRaw, 6, 6, 0x3800,
		[]uint32{0, 2, 4, 6, 6, 6, 6}, []uint32{1, 2, 0, 2, 0, 1}); err != nil {
		t.Fatalf("AddRelation UNDIR: %v", err)
	}
	if err := w.SetRelationName(2, "UNDIR"); err != nil {
		t.Fatalf("SetRelationName UNDIR: %v", err)
	}

	if err := w.Finalize(); err != nil {
		t.Fatalf("Finalize: %v", err)
	}

	snap, err := impulse.OpenSnapshot(path)
	if err != nil {
		os.RemoveAll(tmpDir)
		t.Fatalf("OpenSnapshot: %v", err)
	}
	return path, snap, func() {
		snap.Close()
		os.RemoveAll(tmpDir)
	}
}

func TestFluentV11MultiDomainE2E(t *testing.T) {
	_, snap, cleanup := buildRichE2ESnapshot(t)
	defer cleanup()

	// 1. 2-hop FOLLOWS from User 0 => {3, 4}
	hop2, err := snap.Domain("User").Traverse(0).Out("FOLLOWS").Out("FOLLOWS").ToSlice()
	if err != nil {
		t.Fatalf("2-hop Out failed: %v", err)
	}
	if len(hop2) != 2 || hop2[0] != 3 || hop2[1] != 4 {
		t.Fatalf("expected [3 4], got %v", hop2)
	}

	// 2. Transitive+ from User 0 => {1,2,3,4,5}, filtered age > 21 => {1(25), 2(30), 4(42), 5(50)}
	adults, err := snap.Domain("User").Traverse(0).
		OutTransitive("FOLLOWS", false).
		FilterInt("age", ">", 21).
		ToSlice()
	if err != nil {
		t.Fatalf("OutTransitive+FilterInt failed: %v", err)
	}
	if len(adults) != 4 || adults[0] != 1 || adults[1] != 2 || adults[2] != 4 || adults[3] != 5 {
		t.Fatalf("expected [1 2 4 5], got %v", adults)
	}

	// 3. Cross-domain Kleisli chain: User(0) -[:FOLLOWS*]-> filter(age>=30) -[:BOUGHT]-> Item => {2, 3}
	items, err := snap.Domain("User").Traverse(0).
		OutTransitive("FOLLOWS", true).
		FilterInt("age", ">=", 30).
		Out("BOUGHT").
		ToSlice()
	if err != nil {
		t.Fatalf("cross-domain chain failed: %v", err)
	}
	if len(items) != 2 || items[0] != 2 || items[1] != 3 {
		t.Fatalf("expected items [2 3], got %v", items)
	}

	// 4. Set algebra: (TraverseAll age >= 30) Exclude (Traverse(4, 5)) => {2}
	all30 := snap.Domain("User").TraverseAll().FilterInt("age", ">=", 30)
	excl := snap.Domain("User").Traverse(4, 5)
	diffCnt, err := all30.Exclude(excl).Count()
	if err != nil {
		t.Fatalf("Exclude Count failed: %v", err)
	}
	if diffCnt != 1 {
		t.Fatalf("expected count 1, got %d", diffCnt)
	}

	// 5. Union & Intersect
	u1 := snap.Domain("User").Traverse(0, 1)
	u2 := snap.Domain("User").Traverse(1, 2)
	inter, err := u1.Intersect(u2).ToSlice()
	if err != nil || len(inter) != 1 || inter[0] != 1 {
		t.Fatalf("expected intersect [1], got %v (err=%v)", inter, err)
	}
	uniCnt, err := u1.Union(u2).Count()
	if err != nil || uniCnt != 3 {
		t.Fatalf("expected union count 3, got %d (err=%v)", uniCnt, err)
	}
}

func TestZeroAllocHotPathExecution(t *testing.T) {
	_, snap, cleanup := buildRichE2ESnapshot(t)
	defer cleanup()

	impb, err := snap.Domain("User").Traverse(0).Out("FOLLOWS").Out("FOLLOWS").Compile(true)
	if err != nil {
		t.Fatalf("Compile failed: %v", err)
	}
	ws, err := impulse.NewVmWorkspace(256 * 1024)
	if err != nil {
		t.Fatalf("NewVmWorkspace failed: %v", err)
	}
	defer ws.Close()

	// Warmup
	if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
		t.Fatalf("warmup Execute failed: %d", st)
	}

	allocs := testing.AllocsPerRun(500, func() {
		if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
			t.Fatalf("Execute failed: %d", st)
		}
		v, ok := ws.OutputScalarU64(0)
		if !ok || v != 2 {
			t.Fatalf("expected scalar 2, got %d (ok=%v)", v, ok)
		}
	})
	if allocs != 0 {
		t.Fatalf("expected 0 Go heap allocations per VM Execute hot-path call, got %.2f", allocs)
	}
}

func TestMemorySoakAndLifecycle(t *testing.T) {
	path, _, cleanup := buildRichE2ESnapshot(t)
	defer cleanup()

	var m0, m1 runtime.MemStats
	runtime.GC()
	runtime.ReadMemStats(&m0)

	ws, err := impulse.NewVmWorkspace(256 * 1024)
	if err != nil {
		t.Fatalf("NewVmWorkspace: %v", err)
	}
	defer ws.Close()

	for i := 0; i < 500; i++ {
		snap, err := impulse.OpenSnapshot(path)
		if err != nil {
			t.Fatalf("iter %d OpenSnapshot: %v", i, err)
		}
		impb, err := snap.Domain("User").Traverse(0).Out("FOLLOWS").Compile(true)
		if err != nil {
			snap.Close()
			t.Fatalf("iter %d Compile: %v", i, err)
		}
		if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
			snap.Close()
			t.Fatalf("iter %d Execute: %d", i, st)
		}
		snap.Close()
	}

	runtime.GC()
	runtime.ReadMemStats(&m1)
	// Heap growth after 500 open/compile/execute/close cycles must stay well under 4 MB.
	if m1.HeapAlloc > m0.HeapAlloc+4*1024*1024 {
		t.Fatalf("memory soak heap grew excessively: before=%d after=%d", m0.HeapAlloc, m1.HeapAlloc)
	}
}

func TestConcurrentReadOnlyStress(t *testing.T) {
	_, snap, cleanup := buildRichE2ESnapshot(t)
	defer cleanup()

	impb, err := snap.Domain("User").Traverse(0).OutTransitive("FOLLOWS", false).Compile(true)
	if err != nil {
		t.Fatalf("Compile: %v", err)
	}

	const workers = 8
	const iters = 250
	var wg sync.WaitGroup
	errCh := make(chan error, workers)

	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			ws, err := impulse.NewVmWorkspace(256 * 1024)
			if err != nil {
				errCh <- err
				return
			}
			defer ws.Close()
			for i := 0; i < iters; i++ {
				if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
					errCh <- impulse.ErrInvalidArgument
					return
				}
				v, ok := ws.OutputScalarU64(0)
				if !ok || v != 5 {
					errCh <- impulse.ErrInvalidArgument
					return
				}
			}
		}()
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatalf("concurrent worker failed: %v", err)
	}
}

func BenchmarkFluent2HopPreCompiled(b *testing.B) {
	_, snap, cleanup := buildRichE2ESnapshot(b)
	defer cleanup()

	impb, err := snap.Domain("User").Traverse(0).Out("FOLLOWS").Out("FOLLOWS").Compile(true)
	if err != nil {
		b.Fatalf("Compile: %v", err)
	}
	ws, err := impulse.NewVmWorkspace(256 * 1024)
	if err != nil {
		b.Fatalf("NewVmWorkspace: %v", err)
	}
	defer ws.Close()

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
			b.Fatalf("Execute: %d", st)
		}
	}
}

func BenchmarkImpLogTransitivePreCompiled(b *testing.B) {
	_, snap, cleanup := buildRichE2ESnapshot(b)
	defer cleanup()

	impb, err := impulse.CompileImpLog(".seed(0)\nreach(X, Y) :- FOLLOWS(X, Y).\nreach(X, Z) :- reach(X, Y), FOLLOWS(Y, Z).\n?- reach(0, Y).", snap)
	if err != nil {
		b.Fatalf("CompileImpLog: %v", err)
	}
	ws, err := impulse.NewVmWorkspace(256 * 1024)
	if err != nil {
		b.Fatalf("NewVmWorkspace: %v", err)
	}
	defer ws.Close()

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
			b.Fatalf("Execute: %d", st)
		}
	}
}

func BenchmarkKernelTrianglesPreCompiled(b *testing.B) {
	_, snap, cleanup := buildRichE2ESnapshot(b)
	defer cleanup()

	impb, err := impulse.CompileImpK(`r = triangles("UNDIR")`, snap)
	if err != nil {
		b.Fatalf("CompileImpK: %v", err)
	}
	ws, err := impulse.NewVmWorkspace(256 * 1024)
	if err != nil {
		b.Fatalf("NewVmWorkspace: %v", err)
	}
	defer ws.Close()

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if st := ws.Execute(impb, snap, nil, 0, ^uint64(0)); st != impulse.VmOk {
			b.Fatalf("Execute: %d", st)
		}
	}
}
