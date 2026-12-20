package impulse

/*
#include "impulse_vm.h"
#include <stdlib.h>
*/
import "C"

import (
	"errors"
	"fmt"
	"runtime"
	"strings"
	"unsafe"
)

// CompileImpK compiles an ImpK (.impk) script against a Snapshot into validated v0.11 .impb bytecode.
func CompileImpK(script string, snapshot *Snapshot) ([]byte, error) {
	if snapshot == nil || snapshot.Ptr() == nil {
		return nil, errors.New("snapshot must not be nil")
	}
	cScript := C.CString(script)
	defer C.free(unsafe.Pointer(cScript))

	var outPtr *C.uint8_t
	var outLen C.size_t
	errBuf := make([]C.char, 512)
	rc := C.impulse_compile_impk(
		cScript,
		snapshot.Ptr(),
		1,
		&outPtr,
		&outLen,
		&errBuf[0],
		C.size_t(len(errBuf)),
	)
	runtime.KeepAlive(snapshot)
	if rc != 0 || outPtr == nil {
		msg := C.GoString(&errBuf[0])
		if msg == "" {
			msg = fmt.Sprintf("impulse_compile_impk failed: rc=%d", int(rc))
		}
		return nil, errors.New(msg)
	}
	defer C.impulse_vm_free_bytes(outPtr)
	return C.GoBytes(unsafe.Pointer(outPtr), C.int(outLen)), nil
}

// OutputI64Slice copies a terminal OP_COLLECT i64 output slot into a Go []int64 slice.
func (w *VmWorkspace) OutputI64Slice(slot uint32) ([]int64, error) {
	if w.ws == nil {
		return nil, errors.New("workspace closed")
	}
	var view C.impulse_vm_output_view_t
	if C.impulse_vm_get_output(w.ws, C.uint32_t(slot), &view) == 0 {
		runtime.KeepAlive(w)
		return nil, fmt.Errorf("output slot %d not available", slot)
	}
	n := int(view.length)
	out := make([]int64, n)
	if n > 0 && view.i64_data != nil {
		raw := unsafe.Slice((*int64)(unsafe.Pointer(view.i64_data)), n)
		copy(out, raw)
	}
	runtime.KeepAlive(w)
	return out, nil
}

// OutputF64Slice copies a terminal OP_COLLECT f64 output slot into a Go []float64 slice.
func (w *VmWorkspace) OutputF64Slice(slot uint32) ([]float64, error) {
	if w.ws == nil {
		return nil, errors.New("workspace closed")
	}
	var view C.impulse_vm_output_view_t
	if C.impulse_vm_get_output(w.ws, C.uint32_t(slot), &view) == 0 {
		runtime.KeepAlive(w)
		return nil, fmt.Errorf("output slot %d not available", slot)
	}
	n := int(view.length)
	out := make([]float64, n)
	if n > 0 && view.f64_data != nil {
		raw := unsafe.Slice((*float64)(unsafe.Pointer(view.f64_data)), n)
		copy(out, raw)
	}
	runtime.KeepAlive(w)
	return out, nil
}

// OutputBoolSlice decodes a terminal OP_COLLECT frontier/bool output slot into a Go []bool slice.
func (w *VmWorkspace) OutputBoolSlice(slot uint32) ([]bool, error) {
	if w.ws == nil {
		return nil, errors.New("workspace closed")
	}
	var view C.impulse_vm_output_view_t
	if C.impulse_vm_get_output(w.ws, C.uint32_t(slot), &view) == 0 {
		runtime.KeepAlive(w)
		return nil, fmt.Errorf("output slot %d not available", slot)
	}
	n := int(view.length)
	out := make([]bool, n)
	if n > 0 && view.bool_data_bits != nil {
		words := unsafe.Slice((*uint64)(unsafe.Pointer(view.bool_data_bits)), (n+63)/64)
		for i := 0; i < n; i++ {
			out[i] = ((words[i>>6] >> uint(i&63)) & 1) != 0
		}
	}
	runtime.KeepAlive(w)
	return out, nil
}

// GraphKernels provides a typed facade over all 16 OP_GRAPH_KERNEL (0x3B) subops (0..15).
type GraphKernels struct {
	snapshot     *Snapshot
	scratchBytes int
}

// Kernels returns a GraphKernels facade bound to this Snapshot.
func (s *Snapshot) Kernels() *GraphKernels {
	return &GraphKernels{snapshot: s, scratchBytes: 4 * 1024 * 1024}
}

func quoteImpKStr(s string) string {
	esc := strings.ReplaceAll(s, `\`, `\\`)
	esc = strings.ReplaceAll(esc, `"`, `\"`)
	return `"` + esc + `"`
}

func formatImpKSeeds(seeds []uint64) string {
	parts := make([]string, len(seeds))
	for i, id := range seeds {
		parts[i] = fmt.Sprintf("%d", id)
	}
	return "[" + strings.Join(parts, ", ") + "]"
}

func (k *GraphKernels) exec(script string) (*VmWorkspace, error) {
	impb, err := CompileImpK(script, k.snapshot)
	if err != nil {
		return nil, err
	}
	ws, err := NewVmWorkspace(uint64(k.scratchBytes))
	if err != nil {
		return nil, err
	}
	st := ws.Execute(impb, k.snapshot, nil, 0, ^uint64(0))
	if st != VmOk {
		ws.Close()
		return nil, fmt.Errorf("impulse VM execution failed: status=%d", uint32(st))
	}
	return ws, nil
}

// CC executes Subop 0: Afforest Weakly Connected Components.
func (k *GraphKernels) CC(relation string) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = cc(%s)", quoteImpKStr(relation)))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// KCore executes Subop 1: Exact k-core coreness numbers.
func (k *GraphKernels) KCore(relation string) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = kcore(%s)", quoteImpKStr(relation)))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// KCoreFrontier executes Subop 2: k-core frontier boolean mask (coreness >= minK).
func (k *GraphKernels) KCoreFrontier(relation string, minK uint16) ([]bool, error) {
	ws, err := k.exec(fmt.Sprintf("r = kcore_frontier(%s, %d)", quoteImpKStr(relation), minK))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputBoolSlice(0)
}

// Triangles executes Subop 3: Exact global triangle count.
func (k *GraphKernels) Triangles(relation string) (uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = triangles(%s)", quoteImpKStr(relation)))
	if err != nil {
		return 0, err
	}
	defer ws.Close()
	v, ok := ws.OutputScalarU64(0)
	if !ok {
		return 0, errors.New("empty scalar output")
	}
	return v, nil
}

// TrianglesVec executes Subop 4: Per-vertex triangle counts.
func (k *GraphKernels) TrianglesVec(relation string) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = triangles_vec(%s)", quoteImpKStr(relation)))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// BfsLevels executes Subop 5: Direction-optimizing BFS hop distances (-1 = unreachable).
func (k *GraphKernels) BfsLevels(relation string, seeds []uint64, maxDepth uint16) ([]int64, error) {
	script := fmt.Sprintf("r = bfs_levels(%s, %s)", quoteImpKStr(relation), formatImpKSeeds(seeds))
	if maxDepth > 0 {
		script = fmt.Sprintf("r = bfs_levels(%s, %s, %d)", quoteImpKStr(relation), formatImpKSeeds(seeds), maxDepth)
	}
	ws, err := k.exec(script)
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputI64Slice(0)
}

// BfsParent executes Subop 6: Direction-optimizing BFS predecessor tree.
func (k *GraphKernels) BfsParent(relation string, seeds []uint64, maxDepth uint16) ([]int64, error) {
	script := fmt.Sprintf("r = bfs_parent(%s, %s)", quoteImpKStr(relation), formatImpKSeeds(seeds))
	if maxDepth > 0 {
		script = fmt.Sprintf("r = bfs_parent(%s, %s, %d)", quoteImpKStr(relation), formatImpKSeeds(seeds), maxDepth)
	}
	ws, err := k.exec(script)
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputI64Slice(0)
}

// SsspDelta executes Subop 7: Delta-stepping SSSP shortest distances.
func (k *GraphKernels) SsspDelta(relation string, seeds []uint64, weightAttr string) ([]float64, error) {
	script := fmt.Sprintf("r = sssp_delta(%s, %s)", quoteImpKStr(relation), formatImpKSeeds(seeds))
	if weightAttr != "" {
		script = fmt.Sprintf("r = sssp_delta(%s, %s, %s)", quoteImpKStr(relation), formatImpKSeeds(seeds), quoteImpKStr(weightAttr))
	}
	ws, err := k.exec(script)
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputF64Slice(0)
}

// PageRankPull executes Subop 8: Pull-based PageRank.
func (k *GraphKernels) PageRankPull(relation string, damping float64, iters uint16) ([]float64, error) {
	ws, err := k.exec(fmt.Sprintf("r = pagerank_pull(%s, %g, %d)", quoteImpKStr(relation), damping, iters))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputF64Slice(0)
}

// SCC executes Subop 9: Forward-Backward + Coloring Strongly Connected Components.
func (k *GraphKernels) SCC(relation string) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = scc(%s)", quoteImpKStr(relation)))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// TopoSort executes Subop 10: Kahn's topological sort.
func (k *GraphKernels) TopoSort(relation string) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = topo_sort(%s)", quoteImpKStr(relation)))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// LPA executes Subop 11: Label Propagation community detection.
func (k *GraphKernels) LPA(relation string, iters uint16) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = lpa(%s, %d)", quoteImpKStr(relation), iters))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// MsfBoruvka executes Subop 12: Boruvka Minimum Spanning Forest total weight.
func (k *GraphKernels) MsfBoruvka(relation string, weightAttr string) (float64, error) {
	script := fmt.Sprintf("r = msf_boruvka(%s)", quoteImpKStr(relation))
	if weightAttr != "" {
		script = fmt.Sprintf("r = msf_boruvka(%s, %s)", quoteImpKStr(relation), quoteImpKStr(weightAttr))
	}
	ws, err := k.exec(script)
	if err != nil {
		return 0, err
	}
	defer ws.Close()
	vals, err := ws.OutputF64Slice(0)
	if err != nil {
		return 0, err
	}
	if len(vals) == 0 {
		return 0, errors.New("empty scalar output")
	}
	return vals[0], nil
}

// PprAcl executes Subop 13: Andersen-Chung-Lang Personalized PageRank.
func (k *GraphKernels) PprAcl(relation string, seeds []uint64, alpha float64, epsExp uint16) ([]float64, error) {
	ws, err := k.exec(fmt.Sprintf("r = ppr_acl(%s, %s, %g, %d)", quoteImpKStr(relation), formatImpKSeeds(seeds), alpha, epsExp))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputF64Slice(0)
}

// LinkPredCn executes Subop 14: Common Neighbors link prediction from srcNode.
func (k *GraphKernels) LinkPredCn(relation string, srcNode uint64) ([]uint64, error) {
	ws, err := k.exec(fmt.Sprintf("r = link_pred_cn(%s, %d)", quoteImpKStr(relation), srcNode))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// LinkPredJaccard executes Subop 15: Jaccard link prediction from srcNode.
func (k *GraphKernels) LinkPredJaccard(relation string, srcNode uint64) ([]float64, error) {
	ws, err := k.exec(fmt.Sprintf("r = link_pred_jaccard(%s, %d)", quoteImpKStr(relation), srcNode))
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputF64Slice(0)
}
