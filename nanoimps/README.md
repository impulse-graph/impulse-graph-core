# nanoimps

Standalone, zero-dependency **ISO C99** reader for Impulse Binary Snapshot (`.imps`) **v0.11+** files.

`nanoimps` is designed for C, C++, HPC, SuiteSparse, and GraphBLAS codebases that want direct zero-copy `mmap` access to `.imps` CSR, CSC, COO, and attribute arrays by vendoring two files (`nanoimps.h` and `nanoimps.c`)—without pulling in C++20, Google Highway, OpenMP, or `ImpulseVM`.

## Features

- **2-file drop-in**: Copy `nanoimps.h` and `nanoimps.c` into your project.
- **Strict ISO C99**: Compiles cleanly with `-std=c99 -Wall -Wextra -Wpedantic`.
- **v0.11+ format**: Supports 128B-aligned CSR, CSC, dedicated COO (`coo_order`, optional explicit edge IDs), per-domain `dense_id_width` (2/4/8 bytes), nullable attributes (128B-padded validity bitmaps), 32-bit/64-bit variable-length string/byte columns, secondary indexes, and footer metadata.
- **$O(\text{metadata})$ open by default**: `NANOIMPS_OPEN_DEFAULT` validates the Page 0 header (CRC-16-CCITT), Section 2 UTF-8 string pool, alignment, widths, and byte bounds without touching any topology or attribute payload pages. Pass `NANOIMPS_OPEN_VERIFY_DATA` to opt into $O(|V| + |E|)$ element-level validation.
- **Zero-copy payloads**: All CSR/CSC/COO arrays and attribute/index buffers are returned as direct pointers into the `mmap`'d file or caller-provided buffer.
- **Buffer-only mode**: Define `-DNANOIMPS_NO_MMAP` to omit OS file mapping and use `nanoimps_open_buffer()` exclusively.

## Quick Start

```c
#include "nanoimps.h"
#include <stdio.h>

int main(void) {
    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;

    if (nanoimps_open_file("matrix.imps", NANOIMPS_OPEN_DEFAULT, &snap, &err) != NANOIMPS_OK) {
        fprintf(stderr, "open failed: %s\n", err.message);
        return 1;
    }

    nanoimps_csr_view_t csr;
    if (nanoimps_relation_csr(snap, 0, &csr) == NANOIMPS_OK) {
        /* Direct zero-copy pointers for SuiteSparse / GraphBLAS / custom kernels */
        const uint32_t* row_ptr = (const uint32_t*)csr.row_offsets;
        const uint32_t* col_idx = (const uint32_t*)csr.col_indices;
        (void)row_ptr;
        (void)col_idx;
    }

    nanoimps_close(snap);
    return 0;
}
```

## Build & Test

Using CMake:

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Or with Make:

```bash
make test
make test-asan
```
