package impulse

import (
	"fmt"
	"strconv"
	"strings"
)

// DomainAnchor binds a fluent v0.11 traversal to an explicit node domain (snap.Domain("User")).
type DomainAnchor struct {
	snapshot   *Snapshot
	domainName string
}

// Domain returns a domain-bound entrypoint for v0.11 Kleisli fluent traversals.
func (s *Snapshot) Domain(domainName string) DomainAnchor {
	return DomainAnchor{snapshot: s, domainName: domainName}
}

// Traverse anchors a fluent traversal on one or more dense node IDs in this domain.
func (d DomainAnchor) Traverse(seedNodeIDs ...uint64) *FluentTraversal {
	var b strings.Builder
	b.WriteString("(seed ")
	b.WriteString(quoteImpScmStr(d.domainName))
	for _, id := range seedNodeIDs {
		b.WriteByte(' ')
		b.WriteString(strconv.FormatUint(id, 10))
	}
	b.WriteByte(')')
	return &FluentTraversal{snapshot: d.snapshot, expr: b.String()}
}

// TraverseAll anchors a fluent traversal on all nodes in this domain.
func (d DomainAnchor) TraverseAll() *FluentTraversal {
	return &FluentTraversal{
		snapshot: d.snapshot,
		expr:     fmt.Sprintf("(domain-all %s)", quoteImpScmStr(d.domainName)),
	}
}

// FluentTraversal is an immutable v0.11 Kleisli traversal builder lowering directly to
// ImpScheme IR -> impulse_compile_impscm -> ImpulseVM off-heap execution.
type FluentTraversal struct {
	snapshot *Snapshot
	expr     string
	err      error
}

func quoteImpScmStr(s string) string {
	esc := strings.ReplaceAll(s, `\`, `\\`)
	esc = strings.ReplaceAll(esc, `"`, `\"`)
	return `"` + esc + `"`
}

func normalizeCmpOp(op string) (string, error) {
	switch op {
	case "==", "=":
		return "=", nil
	case "!=", "<", "<=", ">", ">=":
		return op, nil
	default:
		return "", fmt.Errorf("unsupported comparison operator %q", op)
	}
}

// Out appends a single-hop forward walk ((walk :fwd "rel" f)).
func (f *FluentTraversal) Out(relation string) *FluentTraversal {
	if f.err != nil {
		return f
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(walk :fwd %s %s)", quoteImpScmStr(relation), f.expr)}
}

// In appends a single-hop reverse walk ((walk :rev "rel" f)).
func (f *FluentTraversal) In(relation string) *FluentTraversal {
	if f.err != nil {
		return f
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(walk :rev %s %s)", quoteImpScmStr(relation), f.expr)}
}

// Both appends a single-hop bidirectional walk ((walk :both "rel" f)).
func (f *FluentTraversal) Both(relation string) *FluentTraversal {
	if f.err != nil {
		return f
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(walk :both %s %s)", quoteImpScmStr(relation), f.expr)}
}

// OutTransitive appends a transitive forward walk (:transitive+ or :transitive*).
func (f *FluentTraversal) OutTransitive(relation string, includeSeed bool) *FluentTraversal {
	if f.err != nil {
		return f
	}
	mode := ":transitive+"
	if includeSeed {
		mode = ":transitive*"
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(walk :fwd %s %s %s)", quoteImpScmStr(relation), f.expr, mode)}
}

// InTransitive appends a transitive reverse walk (:transitive+ or :transitive*).
func (f *FluentTraversal) InTransitive(relation string, includeSeed bool) *FluentTraversal {
	if f.err != nil {
		return f
	}
	mode := ":transitive+"
	if includeSeed {
		mode = ":transitive*"
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(walk :rev %s %s %s)", quoteImpScmStr(relation), f.expr, mode)}
}

// FilterInt filters the active frontier by an integer domain attribute comparison.
func (f *FluentTraversal) FilterInt(attrName, op string, value int64) *FluentTraversal {
	if f.err != nil {
		return f
	}
	norm, err := normalizeCmpOp(op)
	if err != nil {
		return &FluentTraversal{snapshot: f.snapshot, err: err}
	}
	return &FluentTraversal{
		snapshot: f.snapshot,
		expr:     fmt.Sprintf("(node-filter %s (lambda (u) (%s (attr u %s) %d)))", f.expr, norm, quoteImpScmStr(attrName), value),
	}
}

// FilterFloat filters the active frontier by a floating-point domain attribute comparison.
func (f *FluentTraversal) FilterFloat(attrName, op string, value float64) *FluentTraversal {
	if f.err != nil {
		return f
	}
	norm, err := normalizeCmpOp(op)
	if err != nil {
		return &FluentTraversal{snapshot: f.snapshot, err: err}
	}
	return &FluentTraversal{
		snapshot: f.snapshot,
		expr:     fmt.Sprintf("(node-filter %s (lambda (u) (%s (attr u %s) %s)))", f.expr, norm, quoteImpScmStr(attrName), strconv.FormatFloat(value, 'g', 17, 64)),
	}
}

// Union computes the frontier set union ((set-union a b)).
func (f *FluentTraversal) Union(other *FluentTraversal) *FluentTraversal {
	if f.err != nil {
		return f
	}
	if other == nil || other.err != nil {
		return &FluentTraversal{snapshot: f.snapshot, err: fmt.Errorf("invalid union operand")}
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(set-union %s %s)", f.expr, other.expr)}
}

// Intersect computes the frontier set intersection ((set-intersect a b)).
func (f *FluentTraversal) Intersect(other *FluentTraversal) *FluentTraversal {
	if f.err != nil {
		return f
	}
	if other == nil || other.err != nil {
		return &FluentTraversal{snapshot: f.snapshot, err: fmt.Errorf("invalid intersect operand")}
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(set-intersect %s %s)", f.expr, other.expr)}
}

// Exclude computes the frontier set difference ((set-diff a b)).
func (f *FluentTraversal) Exclude(other *FluentTraversal) *FluentTraversal {
	if f.err != nil {
		return f
	}
	if other == nil || other.err != nil {
		return &FluentTraversal{snapshot: f.snapshot, err: fmt.Errorf("invalid exclude operand")}
	}
	return &FluentTraversal{snapshot: f.snapshot, expr: fmt.Sprintf("(set-diff %s %s)", f.expr, other.expr)}
}

// ToImpScm emits the canonical ImpScheme S-expression query IR.
func (f *FluentTraversal) ToImpScm(countOnly bool) string {
	if countOnly {
		return fmt.Sprintf(`(query (collect :scalar "count" (cardinality %s)))`, f.expr)
	}
	return fmt.Sprintf(`(query (collect :frontier-ids "out" %s))`, f.expr)
}

// Compile compiles this traversal once into validated v0.11 .impb bytecode for zero-allocation execution.
func (f *FluentTraversal) Compile(countOnly bool) ([]byte, error) {
	if f.err != nil {
		return nil, f.err
	}
	return CompileImpScm(f.ToImpScm(countOnly), f.snapshot)
}

// ToSlice executes the traversal and materializes target domain node IDs.
func (f *FluentTraversal) ToSlice() ([]uint64, error) {
	impb, err := f.Compile(false)
	if err != nil {
		return nil, err
	}
	ws, err := f.snapshot.ExecuteImpb(impb, nil, 0)
	if err != nil {
		return nil, err
	}
	defer ws.Close()
	return ws.OutputU64Slice(0)
}

// Count executes the traversal and returns the target frontier cardinality.
func (f *FluentTraversal) Count() (uint64, error) {
	impb, err := f.Compile(true)
	if err != nil {
		return 0, err
	}
	ws, err := f.snapshot.ExecuteImpb(impb, nil, 0)
	if err != nil {
		return 0, err
	}
	defer ws.Close()
	v, ok := ws.OutputScalarU64(0)
	if !ok {
		return 0, nil
	}
	return v, nil
}
