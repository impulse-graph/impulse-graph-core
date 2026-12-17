/*
 * Pure-C11 C-ABI Conformance Test Suite (#146 & #147).
 * Compiled strictly with -std=c11 -Wall -Wextra -Werror -pedantic (no C++)
 * and linked against the shared libimpulse_graph library.
 */

#ifndef _WIN32
  #define _POSIX_C_SOURCE 200809L
  #include <unistd.h>
  #include <fcntl.h>
#endif

/* 1. Header purity: include every public C header in strict C11 mode. */
#include "impulse_graph.h"
#include "impulse_vm.h"
#include "impulse_sidecar.h"
#include "impulse_index.h"
#include "impulse_format_v0_9.h"
#include "impulse_format_v0_10.h"
#include "impulse_format_v0_11.h"
#include "impulse_simd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #define C_ASSERT(cond) do { \
      if (!(cond)) { \
          fprintf(stderr, "C11 CONFORMANCE ASSERTION FAILED: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
          abort(); \
      } \
  } while (0)
#else
  static int g_diag_fd = 2;
  #define C_ASSERT(cond) do { \
      if (!(cond)) { \
          char _msg[512]; \
          int _n = snprintf(_msg, sizeof(_msg), "C11 CONFORMANCE ASSERTION FAILED: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
          if (_n > 0) { \
              ssize_t _wr = write(g_diag_fd, _msg, (size_t)_n); \
              (void)_wr; \
          } \
          abort(); \
      } \
  } while (0)
#endif

static void test_abi_and_version_discovery(void) {
    C_ASSERT(impulse_abi_version() == IMPULSE_ABI_VERSION);
    C_ASSERT(impulse_abi_version() >= 1u);

    uint32_t expected_packed =
        ((uint32_t)IMPULSE_VERSION_MAJOR << 16) |
        ((uint32_t)IMPULSE_VERSION_MINOR << 8)  |
         (uint32_t)IMPULSE_VERSION_PATCH;
    C_ASSERT(impulse_library_version_packed() == expected_packed);

    const char* ver_str = impulse_library_version_string();
    C_ASSERT(ver_str != NULL);
    C_ASSERT(strcmp(ver_str, "0.11.0") == 0);
}

static void test_status_stringifiers(void) {
    for (int s = 0; s <= (int)IMPULSE_ERR_BUFFER_OVERFLOW; ++s) {
        const char* str = impulse_status_string((impulse_status_t)s);
        C_ASSERT(str != NULL);
        C_ASSERT(strlen(str) > 0);
        C_ASSERT(strcmp(str, "UNKNOWN_STATUS") != 0);
    }
    C_ASSERT(strcmp(impulse_status_string(IMPULSE_OK), "IMPULSE_OK") == 0);
    C_ASSERT(strcmp(impulse_status_string((impulse_status_t)999), "UNKNOWN_STATUS") == 0);

    for (uint32_t s = 0; s <= IMPULSE_VM_ERR_DIV_BY_ZERO; ++s) {
        const char* str = impulse_vm_status_string(s);
        C_ASSERT(str != NULL);
        C_ASSERT(strlen(str) > 0);
        C_ASSERT(strcmp(str, "UNKNOWN_VM_STATUS") != 0);
    }
    C_ASSERT(strcmp(impulse_vm_status_string(IMPULSE_VM_OK), "IMPULSE_VM_OK") == 0);
    C_ASSERT(strcmp(impulse_vm_status_string(999u), "UNKNOWN_VM_STATUS") == 0);
}

static void test_null_pointer_safety(void) {
    impulse_status_t st = IMPULSE_OK;
    C_ASSERT(impulse_snapshot_open(NULL, &st) == NULL);
    C_ASSERT(st != IMPULSE_OK);
    impulse_snapshot_close(NULL);

    C_ASSERT(impulse_snapshot_magic(NULL) == 0u);
    C_ASSERT(impulse_snapshot_version(NULL) == 0u);
    C_ASSERT(impulse_snapshot_file_size(NULL) == 0u);
    C_ASSERT(impulse_snapshot_domain_count(NULL) == 0u);
    C_ASSERT(impulse_snapshot_relation_count(NULL) == 0u);
    C_ASSERT(impulse_snapshot_get_index_count(NULL) == 0u);
    C_ASSERT(!impulse_snapshot_is_reachable(NULL, 0, 0, 0));

    impulse_snapshot_header_info_t hdr_info;
    C_ASSERT(impulse_snapshot_get_header(NULL, &hdr_info) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(impulse_snapshot_get_domain_entry(NULL, 0, NULL, NULL) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(impulse_snapshot_get_relation_entry(NULL, 0, NULL) == IMPULSE_ERR_INVALID_ARGUMENT);

    /* Writer & delta layer NULL safety */
    C_ASSERT(impulse_writer_add_domain(NULL, 0, 0, "User") == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(impulse_writer_finalize(NULL) == IMPULSE_ERR_INVALID_ARGUMENT);
    impulse_writer_destroy(NULL);
    C_ASSERT(impulse_delta_layer_add_edge(NULL, 0, 1) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(!impulse_delta_layer_is_tombstoned(NULL, 0, 1));
    impulse_delta_layer_destroy(NULL);

    /* VM NULL safety */
    impulse_vm_workspace_t* ws = NULL;
    C_ASSERT(impulse_workspace_init(NULL, 0, &ws) == IMPULSE_VM_ERR_INVALID_OPERAND);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    impulse_vm_validation_t vr = impulse_vm_validate(NULL, 0);
    C_ASSERT(vr.status != IMPULSE_VM_OK);

    impulse_vm_memory_plan_t plan;
    C_ASSERT(impulse_vm_plan_memory(NULL, 0, NULL, 1, &plan) == IMPULSE_VM_ERR_INVALID_OPERAND);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    C_ASSERT(impulse_vm_prepare_snapshot(NULL) == IMPULSE_VM_ERR_NULL_SNAPSHOT);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    C_ASSERT(impulse_vm_execute(NULL, 0, NULL, NULL, NULL, NULL, 0, NULL) == IMPULSE_VM_ERR_INVALID_OPERAND);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    C_ASSERT(impulse_vm_get_state(NULL) == NULL);
    C_ASSERT(impulse_vm_get_output_count(NULL) == 0u);
    impulse_vm_output_view_t ov;
    C_ASSERT(impulse_vm_get_output(NULL, 0, &ov) == 0);

    /* Statement & compiler NULL safety */
    impulse_stmt_t* stmt = NULL;
    C_ASSERT(impulse_stmt_prepare(NULL, NULL, &stmt) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);
    C_ASSERT(impulse_stmt_buffer_size(NULL) == 0u);
    C_ASSERT(impulse_stmt_bind_node(NULL, "$seed", 0) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(impulse_stmt_execute(NULL, NULL, 0) == IMPULSE_ERR_INVALID_ARGUMENT);
    impulse_stmt_finalize(NULL);

    char asm_buf[64];
    C_ASSERT(impulse_compile_to_impas(NULL, NULL, IMPULSE_LANG_CYPHER, asm_buf, sizeof(asm_buf), NULL) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    impulse_execution_result_t exec_res;
    C_ASSERT(impulse_exec(NULL, NULL, 0, &exec_res) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);
}

static void test_lifecycle_error_channel_and_zero_stdio(void) {
    const char* path = "impulse_c11_conformance_test.imps";
    impulse_writer_t* w = impulse_writer_create(path, 0);
    C_ASSERT(w != NULL);
    C_ASSERT(impulse_writer_add_domain(w, 0, 0, "User") == IMPULSE_OK);

    uint32_t row_off[5] = {0, 2, 3, 3, 3};
    uint32_t col_tgt[3] = {1, 2, 3};
    C_ASSERT(impulse_writer_add_relation(w, 0, 0, 0, 4, 3, 0,
                                         row_off, sizeof(row_off),
                                         col_tgt, sizeof(col_tgt)) == IMPULSE_OK);
    C_ASSERT(impulse_writer_finalize(w) == IMPULSE_OK);

    impulse_status_t open_rc = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(path, &open_rc);
    C_ASSERT(open_rc == IMPULSE_OK && snap != NULL);

    /* Redirect stdout/stderr during error-path exercise to verify 0 stdio writes. */
#ifndef _WIN32
    fflush(stdout);
    fflush(stderr);
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    C_ASSERT(pipe(out_pipe) == 0);
    C_ASSERT(pipe(err_pipe) == 0);
    int saved_out = dup(STDOUT_FILENO);
    int saved_err = dup(STDERR_FILENO);
    C_ASSERT(saved_out >= 0 && saved_err >= 0);
    g_diag_fd = saved_err;
    C_ASSERT(dup2(out_pipe[1], STDOUT_FILENO) >= 0);
    C_ASSERT(dup2(err_pipe[1], STDERR_FILENO) >= 0);
    close(out_pipe[1]);
    close(err_pipe[1]);
#endif

    /* Trigger syntax error in impulse_stmt_prepare -> non-empty g_last_error */
    impulse_clear_last_error();
    C_ASSERT(strlen(impulse_get_last_error()) == 0);

    impulse_stmt_t* bad_stmt = NULL;
    C_ASSERT(impulse_stmt_prepare(snap, "(((", &bad_stmt) != IMPULSE_OK);
    C_ASSERT(bad_stmt == NULL);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    /* Trigger compiler error in impulse_compile_to_impas -> non-empty g_last_error */
    impulse_clear_last_error();
    char tiny_buf[4];
    size_t written = 0;
    C_ASSERT(impulse_compile_to_impas(snap, "MATCH (u:User)-[:rel_0]->(v:User) RETURN v",
                                      IMPULSE_LANG_CYPHER, tiny_buf, sizeof(tiny_buf), &written) == IMPULSE_ERR_BUFFER_OVERFLOW);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    /* Valid prepare clears g_last_error */
    impulse_stmt_t* stmt = NULL;
    C_ASSERT(impulse_stmt_prepare(snap, "MATCH (u:User)-[:rel_0]->(v:User) WHERE u.id = $seed RETURN v", &stmt) == IMPULSE_OK);
    C_ASSERT(stmt != NULL);
    C_ASSERT(strlen(impulse_get_last_error()) == 0);

    /* Undersized buffer in impulse_stmt_execute sets g_last_error */
    uint8_t too_small[8] = {0};
    C_ASSERT(impulse_stmt_execute(stmt, too_small, sizeof(too_small)) == IMPULSE_ERR_INVALID_ARGUMENT);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    /* Valid execute clears g_last_error and returns expected bitset */
    size_t buf_sz = impulse_stmt_buffer_size(stmt);
    C_ASSERT(buf_sz > 0);
    uint8_t* buf = (uint8_t*)malloc(buf_sz);
    C_ASSERT(buf != NULL);

    C_ASSERT(impulse_stmt_bind_node(stmt, "$seed", 0) == IMPULSE_OK);
    C_ASSERT(impulse_stmt_execute(stmt, buf, buf_sz) == IMPULSE_OK);
    C_ASSERT(strlen(impulse_get_last_error()) == 0);

    const uint64_t* words = (const uint64_t*)impulse_stmt_column_data(stmt, 0);
    C_ASSERT(words != NULL);
    C_ASSERT((words[0] & 0xFULL) == ((1ULL << 1) | (1ULL << 2)));

    /* Repeated execution with same buffer */
    for (int i = 0; i < 32; ++i) {
        C_ASSERT(impulse_stmt_execute(stmt, buf, buf_sz) == IMPULSE_OK);
    }

    /* Bad .impb in impulse_vm_execute sets g_last_error */
    uint8_t bad_impb[32] = {0};
    const size_t ws_cap = 512u * 1024u;
    uint8_t* ws_raw = (uint8_t*)malloc(ws_cap + 128u);
    C_ASSERT(ws_raw != NULL);
    uintptr_t aligned = ((uintptr_t)ws_raw + 127u) & ~(uintptr_t)127u;
    impulse_vm_workspace_t* ws = NULL;
    C_ASSERT(impulse_workspace_init((void*)aligned, ws_cap, &ws) == IMPULSE_VM_OK);
    C_ASSERT(impulse_vm_execute(bad_impb, sizeof(bad_impb), snap, NULL, ws, NULL, 0, NULL) != IMPULSE_VM_OK);
    C_ASSERT(strlen(impulse_get_last_error()) > 0);

    free(ws_raw);
    free(buf);
    impulse_stmt_finalize(stmt);

#ifndef _WIN32
    fflush(stdout);
    fflush(stderr);
    C_ASSERT(dup2(saved_out, STDOUT_FILENO) >= 0);
    C_ASSERT(dup2(saved_err, STDERR_FILENO) >= 0);
    g_diag_fd = STDERR_FILENO;
    close(saved_out);
    close(saved_err);

    char drain[64];
    ssize_t out_n = read(out_pipe[0], drain, sizeof(drain));
    ssize_t err_n = read(err_pipe[0], drain, sizeof(drain));
    close(out_pipe[0]);
    close(err_pipe[0]);
    C_ASSERT(out_n == 0);
    C_ASSERT(err_n == 0);
#endif

    impulse_snapshot_close(snap);
    remove(path);
}

int main(void) {
    test_abi_and_version_discovery();
    test_status_stringifiers();
    test_null_pointer_safety();
    test_lifecycle_error_channel_and_zero_stdio();
    printf("=== All Pure-C11 C-ABI Conformance Tests Passed ===\n");
    return 0;
}
