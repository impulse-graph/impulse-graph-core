# nanoimps

Standalone, zero-dependency **ISO C99** reader for Impulse Binary Snapshot (`.imps`) **v0.11+** files.

`nanoimps` is designed for C, C++, HPC, SuiteSparse, and GraphBLAS codebases that want direct zero-copy `mmap` access to `.imps` CSR, CSC, COO, and attribute arrays by vendoring two files (`nanoimps.h` and `nanoimps.c`)—without pulling in C++20, Google Highway, OpenMP, or `ImpulseVM`.

> **JVM equivalent**: On Java 21+, `org.impulsegraph:impulse-storage` (with `impulse-api`) already has **zero third-party runtime dependencies** and serves as the lightweight JVM `.imps` reader without pulling in `impulse-vm` or `impulse-compiler`.

---

## Features

- **2-file drop-in or single-header**: Vendor `nanoimps.h` + `nanoimps.c`, install via CMake/`pkg-config`, or generate an stb-style single header (`nanoimps_single.h`).
- **Strict ISO C99**: Compiles cleanly with `-std=c99 -Wall -Wextra -Wpedantic -Wshadow -Wconversion` and MSVC `/W4 /WX`.
- **v0.11+ format**: Supports 128B-aligned CSR, CSC (including `csc_edge_id`), dedicated COO (`coo_order`, optional explicit edge IDs), `SIMPLE_UNDIRECTED` flags (`CSR_SORTED | NO_SELF_LOOPS | SYMMETRIC`), virtual relations, per-domain `dense_id_width` (2/4/8 bytes), nullable attributes (128B-padded validity bitmaps), `DECIMAL64`, `BOOL_BITPACK`, 32-bit/64-bit variable-length string/byte columns, secondary indexes, and footer metadata.
- **$O(\text{metadata})$ open by default**: `NANOIMPS_OPEN_DEFAULT` validates the Page 0 header (CRC-16-CCITT), Section 2 UTF-8 string pool, alignment, widths, and byte bounds without touching any topology or attribute payload pages. Pass `NANOIMPS_OPEN_VERIFY_DATA` to opt into $O(|V| + |E|)$ element-level validation.
- **Zero-copy payloads**: All CSR/CSC/COO arrays and attribute/index buffers are returned as direct pointers into the `mmap`'d file or caller-provided buffer.
- **Buffer-only mode**: Define `-DNANOIMPS_NO_MMAP` to omit OS file mapping and use `nanoimps_open_buffer()` exclusively.

---

## Integration & Packaging

### Option 1: 2-File Drop-In
Copy `nanoimps.h` and `nanoimps.c` into your project and compile `nanoimps.c` as C99.

### Option 2: Single-Header (`stb`-Style)
Generate `nanoimps_single.h` from this directory:

```bash
python3 tools/amalgamate.py -o nanoimps_single.h
```

Then in **exactly one** C or C++ translation unit:

```c
#define NANOIMPS_IMPLEMENTATION
#include "nanoimps_single.h"
```

### Option 3: CMake (`find_package` / `FetchContent`)

```bash
cmake -S nanoimps -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build
cmake --install build
```

In your `CMakeLists.txt`:

```cmake
find_package(nanoimps 0.12 REQUIRED)
target_link_libraries(my_app PRIVATE nanoimps::nanoimps)
```

### Option 4: `pkg-config`

```bash
cc -std=c99 main.c $(pkg-config --cflags --libs nanoimps) -o main
```

---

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
        uint64_t start = 0, end = 0;
        if (nanoimps_csr_row_range(&csr, 0, &start, &end)) {
            for (uint64_t e = start; e < end; ++e) {
                uint64_t tgt = nanoimps_read_id(csr.col_indices, csr.col_idx_width, e);
                printf("0 -> %llu\n", (unsigned long long)tgt);
            }
        }
    }

    nanoimps_close(snap);
    return 0;
}
```

---

## Public API Summary (`nanoimps.h` v0.12.0)

- **Version & Status**: `NANOIMPS_VERSION_MAJOR/MINOR/PATCH`, `nanoimps_version_string()`, `nanoimps_status_string()`
- **Lifecycle**: `nanoimps_open_file()`, `nanoimps_open_buffer()`, `nanoimps_close()`
- **Header & Metadata**: `nanoimps_header()`, `nanoimps_metadata_count()`, `nanoimps_metadata_at()`, `nanoimps_metadata_find()`
- **Catalog**: `nanoimps_domain_count()`, `nanoimps_domain()`, `nanoimps_find_domain()`, `nanoimps_relation_count()`, `nanoimps_relation()`, `nanoimps_find_relation()`
- **Topology Views**: `nanoimps_relation_csr()`, `nanoimps_relation_csc()`, `nanoimps_relation_coo()`, `nanoimps_relation_virtual_children()`, `nanoimps_relation_is_simple_undirected()`
- **Attributes & Indexes**: `nanoimps_domain_attr()`, `nanoimps_find_domain_attr()`, `nanoimps_relation_attr()`, `nanoimps_find_relation_attr()`, `nanoimps_index_count()`, `nanoimps_index()`
- **Inline Helpers**: `nanoimps_csr_row_range()`, `nanoimps_csc_col_range()`, `nanoimps_read_id()`, `nanoimps_attr_is_valid()`, `nanoimps_attr_bool_at()`, `nanoimps_attr_bytes_at()`, `nanoimps_attr_str_at()`

---

## Build & Test

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Or with Make:

```bash
make test
make test-asan
make single-header
```
