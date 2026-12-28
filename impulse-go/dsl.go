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
	"unsafe"
)

// CompileImpScm compiles an ImpScheme (.impscm) S-expression program against a Snapshot
// into validated v0.11 .impb bytecode.
func CompileImpScm(script string, snapshot *Snapshot) ([]byte, error) {
	if snapshot == nil || snapshot.Ptr() == nil {
		return nil, errors.New("snapshot must not be nil")
	}
	cScript := C.CString(script)
	defer C.free(unsafe.Pointer(cScript))

	var outPtr *C.uint8_t
	var outLen C.size_t
	errBuf := make([]C.char, 512)
	rc := C.impulse_compile_impscm(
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
			msg = fmt.Sprintf("impulse_compile_impscm failed: rc=%d", int(rc))
		}
		return nil, errors.New(msg)
	}
	defer C.impulse_vm_free_bytes(outPtr)
	return C.GoBytes(unsafe.Pointer(outPtr), C.int(outLen)), nil
}

// CompileImpLog compiles an ImpLog (.implog) Datalog program against a Snapshot
// into validated v0.11 .impb bytecode.
func CompileImpLog(script string, snapshot *Snapshot) ([]byte, error) {
	if snapshot == nil || snapshot.Ptr() == nil {
		return nil, errors.New("snapshot must not be nil")
	}
	cScript := C.CString(script)
	defer C.free(unsafe.Pointer(cScript))

	var outPtr *C.uint8_t
	var outLen C.size_t
	errBuf := make([]C.char, 512)
	rc := C.impulse_compile_implog(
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
			msg = fmt.Sprintf("impulse_compile_implog failed: rc=%d", int(rc))
		}
		return nil, errors.New(msg)
	}
	defer C.impulse_vm_free_bytes(outPtr)
	return C.GoBytes(unsafe.Pointer(outPtr), C.int(outLen)), nil
}

// ExecuteImpb plans scratch memory, allocates a reusable workspace, and executes
// validated v0.11 .impb bytecode against this Snapshot. Caller must call ws.Close().
func (s *Snapshot) ExecuteImpb(impb []byte, seedIDs []uint64, domainID uint16) (*VmWorkspace, error) {
	if s == nil || s.Ptr() == nil {
		return nil, errors.New("snapshot is closed or nil")
	}
	scratch := uint64(4 * 1024 * 1024)
	if plan, err := PlanMemory(impb, s, 1); err == nil && plan.GuaranteedScratchBytes > scratch {
		scratch = plan.GuaranteedScratchBytes
	}
	ws, err := NewVmWorkspace(scratch)
	if err != nil {
		return nil, err
	}
	st := ws.Execute(impb, s, seedIDs, domainID, ^uint64(0))
	if st != VmOk {
		ws.Close()
		return nil, fmt.Errorf("impulse VM execution failed: status=%d", uint32(st))
	}
	return ws, nil
}

// ImpK compiles and executes an ImpK (.impk) script against this Snapshot.
// Caller must call ws.Close() when finished reading outputs.
func (s *Snapshot) ImpK(script string) (*VmWorkspace, error) {
	impb, err := CompileImpK(script, s)
	if err != nil {
		return nil, err
	}
	return s.ExecuteImpb(impb, nil, 0)
}

// ImpLog compiles and executes an ImpLog (.implog) Datalog program against this Snapshot.
// Caller must call ws.Close() when finished reading outputs.
func (s *Snapshot) ImpLog(script string) (*VmWorkspace, error) {
	impb, err := CompileImpLog(script, s)
	if err != nil {
		return nil, err
	}
	return s.ExecuteImpb(impb, nil, 0)
}

// ImpScm compiles and executes an ImpScheme (.impscm) program against this Snapshot.
// Caller must call ws.Close() when finished reading outputs.
func (s *Snapshot) ImpScm(script string) (*VmWorkspace, error) {
	impb, err := CompileImpScm(script, s)
	if err != nil {
		return nil, err
	}
	return s.ExecuteImpb(impb, nil, 0)
}
