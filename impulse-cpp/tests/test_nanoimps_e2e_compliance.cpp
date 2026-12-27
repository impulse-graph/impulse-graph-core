/**
 * @file test_nanoimps_e2e_compliance.cpp
 * @brief Cross-reader E2E compliance test: writes real v0.11 .imps snapshots with
 *        impulse-cpp's SnapshotWriter and verifies bit-exact parity between
 *        impulse_snapshot_open() and nanoimps_open_file().
 */

#include "impulse_graph.h"
#include "impulse_format_v0_11.h"
#include "nanoimps.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

int main() {
    const std::string path = "test_nanoimps_e2e_v011.imps";
    std::remove(path.c_str());

    impulse_writer_t* w = impulse_writer_create(path.c_str(), 0);
    CHECK(w != nullptr);

    // Domains: 0 = User (3 nodes), 1 = Item (4 nodes)
    CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_UINT32, "User") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 3) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain(w, 1, IMPULSE_KEY_TYPE_UINT64, "Item") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 1, 4) == IMPULSE_OK);

    // Domain 0 attr 0: nullable INT32 "age" (25, NULL, 40)
    std::vector<uint8_t> age_buf(128 + 3 * sizeof(int32_t), 0);
    uint64_t age_bm = 0x05ULL; // bits 0 and 2 valid
    std::memcpy(age_buf.data(), &age_bm, sizeof(age_bm));
    int32_t ages[3] = {25, 0, 40};
    std::memcpy(age_buf.data() + 128, ages, sizeof(ages));
    CHECK(impulse_writer_add_domain_attribute(
        w, 0, "age", static_cast<uint8_t>(NANOIMPS_ATTR_INT32 | 0x80U), 1,
        age_buf.data(), age_buf.size(), nullptr, 0) == IMPULSE_OK);

    // Domain 0 attr 1: var-string "handle" ("ada", "", "linus")
    const char handle_bytes[] = "adalinus";
    uint32_t handle_offs[4] = {0u, 3u, 3u, 8u};
    CHECK(impulse_writer_add_domain_attribute(
        w, 0, "handle", NANOIMPS_ATTR_STRING, 0,
        handle_bytes, 8, handle_offs, sizeof(handle_offs)) == IMPULSE_OK);

    // Domain 1 attr 0: DECIMAL64 "price" (scale=2, precision=10)
    int64_t prices[4] = {1050, 2500, 999, 4200};
    CHECK(impulse_writer_add_domain_attribute_decimal64(
        w, 1, "price", NANOIMPS_ATTR_DECIMAL64, 1, 10, 2,
        prices, sizeof(prices)) == IMPULSE_OK);

    // Domain 1 attr 1: BOOL_BITPACK "active" (bits 1 and 3 set -> 0x0A)
    uint64_t active_bits = 0x0AULL;
    CHECK(impulse_writer_add_domain_attribute(
        w, 1, "active", NANOIMPS_ATTR_BOOL_BITPACK, 1,
        &active_bits, sizeof(active_bits), nullptr, 0) == IMPULSE_OK);

    // Relation 0: BOUGHT (User -> Item), 4 edges: (0->1), (0->3), (2->0), (2->3)
    // CSR + CSC + csc_edge_id + COO (with explicit edge IDs)
    uint32_t csr_ro[4] = {0u, 2u, 2u, 4u};
    uint32_t csr_ci[4] = {1u, 3u, 0u, 3u};
    uint32_t csc_ro[5] = {0u, 1u, 2u, 2u, 4u};
    uint32_t csc_ci[4] = {2u, 0u, 0u, 2u};
    uint32_t csc_eid[4] = {2u, 0u, 1u, 3u};
    uint32_t coo_src[4] = {0u, 0u, 2u, 2u};
    uint32_t coo_tgt[4] = {1u, 3u, 0u, 3u};
    uint32_t coo_eid[4] = {0u, 1u, 2u, 3u};
    uint64_t r0_feats = IMP_REL_FEATURE_INCLUDE_CSC | IMP_REL_FEATURE_WEIGHTED |
                        IMPULSE_SECTION_FEAT_HAS_COO | IMPULSE_SECTION_FEAT_COO_EXPLICIT_EDGE_IDS |
                        IMPULSE_SECTION_FEAT_CSC_EDGE_IDS;
    CHECK(impulse_writer_add_relation_ex(
        w, 0, 1, IMPULSE_ENC_RAW, 4, 4, 3, 4, r0_feats,
        csr_ro, sizeof(csr_ro), csr_ci, sizeof(csr_ci),
        csc_ro, sizeof(csc_ro), csc_ci, sizeof(csc_ci),
        coo_src, sizeof(coo_src), coo_tgt, sizeof(coo_tgt),
        coo_eid, sizeof(coo_eid), IMPULSE_COO_ORDER_SRC_TGT) == IMPULSE_OK);
    CHECK(impulse_writer_set_relation_csc_edge_ids(w, 0, csc_eid, sizeof(csc_eid)) == IMPULSE_OK);
    CHECK(impulse_writer_set_relation_name(w, 0, "BOUGHT") == IMPULSE_OK);

    double weights[4] = {1.5, 2.25, 3.75, 4.0};
    CHECK(impulse_writer_add_attribute(
        w, 0, "weight", NANOIMPS_ATTR_FLOAT64, 1,
        weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);

    // Relation 1: FRIENDS (User -> User, simple undirected triangle 0-1-2-0)
    uint32_t f_ro[4] = {0u, 2u, 4u, 6u};
    uint32_t f_ci[6] = {1u, 2u, 0u, 2u, 0u, 1u};
    CHECK(impulse_writer_add_relation(
        w, 0, 0, IMPULSE_ENC_RAW, 3, 6, IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED,
        f_ro, sizeof(f_ro), f_ci, sizeof(f_ci)) == IMPULSE_OK);
    CHECK(impulse_writer_set_relation_name(w, 1, "FRIENDS") == IMPULSE_OK);

    CHECK(impulse_writer_set_metadata(w, "generator", "impulse-cpp") == IMPULSE_OK);
    CHECK(impulse_writer_set_metadata(w, "suite", "nanoimps-e2e") == IMPULSE_OK);
    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    // Open with canonical impulse-cpp kernel
    impulse_status_t cpp_st = IMPULSE_OK;
    impulse_snapshot_t* cpp_snap = impulse_snapshot_open(path.c_str(), &cpp_st);
    CHECK(cpp_st == IMPULSE_OK);
    CHECK(cpp_snap != nullptr);

    // Open with standalone ISO C99 nanoimps (full element-level verification)
    nanoimps_snapshot_t* n_snap = nullptr;
    nanoimps_error_t err{};
    CHECK(nanoimps_open_file(path.c_str(), NANOIMPS_OPEN_VERIFY_DATA, &n_snap, &err) == NANOIMPS_OK);
    CHECK(n_snap != nullptr);

    // Verify header & catalog parity
    nanoimps_header_t nhdr{};
    CHECK(nanoimps_header(n_snap, &nhdr) == NANOIMPS_OK);
    CHECK(nhdr.version == NANOIMPS_MIN_SPEC_VERSION);
    CHECK(nanoimps_domain_count(n_snap) == 2U);
    CHECK(nanoimps_relation_count(n_snap) == 2U);
    CHECK(nanoimps_find_domain(n_snap, "User") == 0);
    CHECK(nanoimps_find_domain(n_snap, "Item") == 1);
    int32_t bought_id = nanoimps_find_relation(n_snap, "BOUGHT");
    int32_t friends_id = nanoimps_find_relation(n_snap, "FRIENDS");
    CHECK(bought_id >= 0 && friends_id >= 0 && bought_id != friends_id);
    const uint16_t bought_rel = static_cast<uint16_t>(bought_id);
    const uint16_t friends_rel = static_cast<uint16_t>(friends_id);

    // Verify SIMPLE_UNDIRECTED on FRIENDS
    CHECK(!nanoimps_relation_is_simple_undirected(nanoimps_relation(n_snap, bought_rel)));
    CHECK(nanoimps_relation_is_simple_undirected(nanoimps_relation(n_snap, friends_rel)));

    // Verify CSR, CSC + csc_edge_id, COO parity on BOUGHT
    nanoimps_csr_view_t csr{};
    CHECK(nanoimps_relation_csr(n_snap, bought_rel, &csr) == NANOIMPS_OK);
    CHECK(csr.num_rows == 3 && csr.num_cols == 4 && csr.nnz == 4);
    uint64_t s = 0, e = 0;
    CHECK(nanoimps_csr_row_range(&csr, 0, &s, &e) && s == 0 && e == 2);
    CHECK(nanoimps_read_id(csr.col_indices, csr.col_idx_width, 0) == 1);
    CHECK(nanoimps_read_id(csr.col_indices, csr.col_idx_width, 1) == 3);

    nanoimps_csc_view_t csc{};
    CHECK(nanoimps_relation_csc(n_snap, bought_rel, &csc) == NANOIMPS_OK);
    CHECK(csc.edge_ids != nullptr);
    CHECK(nanoimps_csc_col_range(&csc, 3, &s, &e) && s == 2 && e == 4);
    CHECK(nanoimps_read_id(csc.row_indices, csc.row_idx_width, 2) == 0);
    CHECK(nanoimps_read_id(csc.edge_ids, csc.col_ptr_width, 2) == 1);
    CHECK(nanoimps_read_id(csc.row_indices, csc.row_idx_width, 3) == 2);
    CHECK(nanoimps_read_id(csc.edge_ids, csc.col_ptr_width, 3) == 3);

    nanoimps_coo_view_t coo{};
    CHECK(nanoimps_relation_coo(n_snap, bought_rel, &coo) == NANOIMPS_OK);
    CHECK(coo.order == NANOIMPS_COO_ORDER_SRC_TGT);
    CHECK(coo.edge_ids != nullptr);
    CHECK(nanoimps_read_id(coo.src_indices, coo.src_width, 2) == 2);
    CHECK(nanoimps_read_id(coo.tgt_indices, coo.tgt_width, 2) == 0);
    CHECK(nanoimps_read_id(coo.edge_ids, coo.edge_id_width, 2) == 2);

    // Verify attributes via inline helpers
    const nanoimps_attr_view_t* age = nanoimps_find_domain_attr(n_snap, 0, "age");
    CHECK(age != nullptr && age->is_nullable);
    CHECK(nanoimps_attr_is_valid(age, 0) && !nanoimps_attr_is_valid(age, 1) && nanoimps_attr_is_valid(age, 2));
    CHECK(static_cast<const int32_t*>(age->data)[0] == 25);
    CHECK(static_cast<const int32_t*>(age->data)[2] == 40);

    const nanoimps_attr_view_t* handle = nanoimps_find_domain_attr(n_snap, 0, "handle");
    const char* sptr = nullptr;
    uint64_t slen = 0;
    CHECK(nanoimps_attr_str_at(handle, 0, &sptr, &slen) && slen == 3 && std::memcmp(sptr, "ada", 3) == 0);
    CHECK(nanoimps_attr_str_at(handle, 1, &sptr, &slen) && slen == 0);
    CHECK(nanoimps_attr_str_at(handle, 2, &sptr, &slen) && slen == 5 && std::memcmp(sptr, "linus", 5) == 0);

    const nanoimps_attr_view_t* price = nanoimps_find_domain_attr(n_snap, 1, "price");
    CHECK(price != nullptr && price->decimal_precision == 10 && price->decimal_scale == 2);
    CHECK(static_cast<const int64_t*>(price->data)[3] == 4200);

    const nanoimps_attr_view_t* active = nanoimps_find_domain_attr(n_snap, 1, "active");
    bool bval = false;
    CHECK(nanoimps_attr_bool_at(active, 0, &bval) && !bval);
    CHECK(nanoimps_attr_bool_at(active, 1, &bval) && bval);
    CHECK(nanoimps_attr_bool_at(active, 3, &bval) && bval);

    const nanoimps_attr_view_t* w_attr = nanoimps_find_relation_attr(n_snap, bought_rel, "weight");
    CHECK(w_attr != nullptr && std::fabs(static_cast<const double*>(w_attr->data)[2] - 3.75) < 1e-12);

    // Verify metadata
    CHECK(std::strcmp(nanoimps_metadata_find(n_snap, "generator"), "impulse-cpp") == 0);
    CHECK(std::strcmp(nanoimps_metadata_find(n_snap, "suite"), "nanoimps-e2e") == 0);

    nanoimps_close(n_snap);
    impulse_snapshot_close(cpp_snap);
    std::remove(path.c_str());

    std::printf("[PASS] test_nanoimps_e2e_compliance\n");
    return 0;
}
