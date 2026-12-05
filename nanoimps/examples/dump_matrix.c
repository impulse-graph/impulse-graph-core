/**
 * @file dump_matrix.c
 * @brief Minimal C99 example: inspect a v0.11+ .imps snapshot's CSR/CSC/COO matrices and edge weights.
 */

#include "nanoimps.h"

#include <inttypes.h>
#include <stdio.h>

static void print_sample_csr(const nanoimps_csr_view_t* csr) {
    printf("  CSR: %" PRIu64 " x %" PRIu64 ", nnz=%" PRIu64 " (row_ptr=%uB, col_idx=%uB%s)\n",
           csr->num_rows, csr->num_cols, csr->nnz,
           (unsigned)csr->row_ptr_width, (unsigned)csr->col_idx_width,
           csr->is_flat ? ", flat" : "");

    if (csr->is_flat || !csr->row_offsets || !csr->col_indices) {
        return;
    }

    uint64_t preview_rows = csr->num_rows < 5U ? csr->num_rows : 5U;
    for (uint64_t u = 0; u < preview_rows; ++u) {
        uint64_t start = 0, end = 0;
        if (!nanoimps_csr_row_range(csr, u, &start, &end)) {
            continue;
        }
        printf("    row %" PRIu64 " (deg=%" PRIu64 "):", u, end - start);
        uint64_t limit = (end - start) < 8U ? end : (start + 8U);
        for (uint64_t e = start; e < limit; ++e) {
            uint64_t v = nanoimps_read_id(csr->col_indices, csr->col_idx_width, e);
            printf(" %" PRIu64, v);
        }
        if (limit < end) {
            printf(" ...");
        }
        printf("\n");
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <snapshot.imps>\n", argv[0]);
        return 1;
    }

    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;
    nanoimps_status_t st = nanoimps_open_file(argv[1], NANOIMPS_OPEN_DEFAULT, &snap, &err);
    if (st != NANOIMPS_OK) {
        fprintf(stderr, "Failed to open %s: %s (%s)\n",
                argv[1], nanoimps_status_string(st), err.message);
        return 1;
    }

    nanoimps_header_t hdr;
    nanoimps_header(snap, &hdr);
    printf("Snapshot: %s (v0.%u, %" PRIu64 " bytes)\n", argv[1], (unsigned)hdr.version, hdr.file_size);
    printf("Domains: %u, Relations: %u, Indexes: %u, Metadata: %u\n",
           (unsigned)hdr.domain_count, (unsigned)hdr.relation_count,
           (unsigned)hdr.index_count, (unsigned)nanoimps_metadata_count(snap));

    for (uint16_t d = 0; d < nanoimps_domain_count(snap); ++d) {
        const nanoimps_domain_t* dom = nanoimps_domain(snap, d);
        printf("Domain[%u] \"%s\": nodes=%" PRIu64 ", dense_id_width=%uB, attrs=%u\n",
               (unsigned)dom->domain_id, dom->name, dom->node_count,
               (unsigned)dom->dense_id_width, (unsigned)dom->attr_count);
    }

    for (uint16_t r = 0; r < nanoimps_relation_count(snap); ++r) {
        const nanoimps_relation_t* rel = nanoimps_relation(snap, r);
        printf("Relation[%u] \"%s\": (domain %u -> domain %u), edges=%" PRIu64 "\n",
               (unsigned)rel->relation_id, rel->name,
               (unsigned)rel->src_domain_id, (unsigned)rel->tgt_domain_id,
               rel->edge_count);

        nanoimps_csr_view_t csr;
        if (nanoimps_relation_csr(snap, r, &csr) == NANOIMPS_OK) {
            print_sample_csr(&csr);
        }

        nanoimps_csc_view_t csc;
        if (nanoimps_relation_csc(snap, r, &csc) == NANOIMPS_OK) {
            printf("  CSC: %" PRIu64 " x %" PRIu64 ", nnz=%" PRIu64 " (col_ptr=%uB, row_idx=%uB%s)\n",
                   csc.num_rows, csc.num_cols, csc.nnz,
                   (unsigned)csc.col_ptr_width, (unsigned)csc.row_idx_width,
                   csc.is_flat ? ", flat" : "");
        }

        nanoimps_coo_view_t coo;
        if (nanoimps_relation_coo(snap, r, &coo) == NANOIMPS_OK) {
            printf("  COO: %" PRIu64 " x %" PRIu64 ", nnz=%" PRIu64 " (src=%uB, tgt=%uB, order=%u%s)\n",
                   coo.num_rows, coo.num_cols, coo.nnz,
                   (unsigned)coo.src_width, (unsigned)coo.tgt_width,
                   (unsigned)coo.order, coo.edge_ids ? ", explicit_eids" : "");
        }

        for (uint16_t a = 0; a < rel->attr_count; ++a) {
            const nanoimps_attr_view_t* attr = nanoimps_relation_attr(snap, r, a);
            printf("  EdgeAttr[%u] \"%s\": type=0x%02X, dim=%u, bytes=%" PRIu64 "%s\n",
                   (unsigned)a, attr->name, (unsigned)attr->type_code,
                   (unsigned)attr->dimension, attr->data_bytes,
                   attr->is_nullable ? " (nullable)" : "");
        }
    }

    nanoimps_close(snap);
    return 0;
}
