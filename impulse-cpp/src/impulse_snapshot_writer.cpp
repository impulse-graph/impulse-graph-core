/**
 * @file impulse_snapshot_writer.cpp
 * @brief Streaming Impulse Binary Snapshot (.imps) Writer, Delta Layer, and Snapshot Compaction.
 */

#include "impulse_graph_internal.hpp"

extern "C" {

impulse_writer_t* impulse_writer_create(const char* output_file_path, uint64_t global_features) {
    if (!output_file_path) return nullptr;
    try {
        auto w = std::make_unique<impulse_writer_t>();
        w->output_path = output_file_path;
        w->global_features = global_features | IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED;
        return w.release();
    } IMPULSE_C_ABI_CATCH_PTR()
}

impulse_writer_t* impulse_writer_create_stream(impulse_write_fn write_cb, void* user_data, uint64_t global_features) {
    if (!write_cb) return nullptr;
    try {
        auto w = std::make_unique<impulse_writer_t>();
        w->write_cb = write_cb;
        w->user_data = user_data;
        w->global_features = global_features | IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED | IMPULSE_GLOBAL_FEAT_FOOTER_CATALOG;
        return w.release();
    } IMPULSE_C_ABI_CATCH_PTR()
}

impulse_status_t impulse_writer_add_domain(impulse_writer_t* writer, uint16_t domain_id, uint8_t key_type, const char* name) {
    if (!writer || !name) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        impulse_domain_catalog_entry_t dom{};
        dom.domain_id = domain_id;
        dom.key_type = key_type;
        dom.dense_id_width = 0;
        dom.name_offset = 0; // Set during finalize via string table
        dom.node_count = 0;
        dom.attr_count = 0;
        dom.key_attr_index = 0xFFFF;

        writer->domains.push_back(dom);
        writer->domain_names.push_back(name);
        writer->domain_attributes.emplace_back();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_set_domain_node_count(impulse_writer_t* writer, uint16_t domain_index, uint64_t node_count) {
    if (!writer || domain_index >= writer->domains.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    writer->domains[domain_index].node_count = node_count;
    return IMPULSE_OK;
}

impulse_status_t impulse_writer_set_domain_dense_id_width(impulse_writer_t* writer, uint16_t domain_index, uint8_t dense_id_width) {
    if (!writer || domain_index >= writer->domains.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    if (dense_id_width != 0 && dense_id_width != 2 && dense_id_width != 4 && dense_id_width != 8) {
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    writer->domains[domain_index].dense_id_width = dense_id_width;
    return IMPULSE_OK;
}

impulse_status_t impulse_writer_set_domain_key_attr(impulse_writer_t* writer, uint16_t domain_index, uint16_t key_attr_index) {
    if (!writer || domain_index >= writer->domains.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    writer->domains[domain_index].key_attr_index = key_attr_index;
    return IMPULSE_OK;
}

impulse_status_t impulse_writer_add_domain_attribute(
    impulse_writer_t* writer,
    uint16_t domain_index,
    const char* name,
    uint8_t type_code,
    uint32_t dimension,
    const void* data, uint64_t data_bytes,
    const void* offsets, uint64_t offsets_bytes
) {
    if (!writer || !name || domain_index >= writer->domains.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        if (writer->domain_attributes.size() <= domain_index) {
            writer->domain_attributes.resize(writer->domains.size());
        }

        impulse_writer_attr attr;
        attr.name = name;
        attr.type_code = type_code;
        attr.dimension = dimension;

        if (data && data_bytes > 0) {
            attr.data.resize(data_bytes);
            std::memcpy(attr.data.data(), data, data_bytes);
        }
        if (offsets && offsets_bytes > 0) {
            attr.offsets.resize(offsets_bytes);
            std::memcpy(attr.offsets.data(), offsets, offsets_bytes);
        }

        writer->domain_attributes[domain_index].push_back(std::move(attr));
        writer->domains[domain_index].attr_count = static_cast<uint16_t>(writer->domain_attributes[domain_index].size());
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_add_domain_attribute_decimal64(
    impulse_writer_t* writer,
    uint16_t domain_index,
    const char* name,
    uint8_t type_code,
    uint32_t dimension,
    uint16_t precision,
    uint8_t scale,
    const void* data, uint64_t data_bytes
) {
    if (!writer || !name || domain_index >= writer->domains.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    if ((type_code & 0x7Fu) != 0x15u) return IMPULSE_ERR_INVALID_ARGUMENT;
    if (precision < 1u || precision > 18u || static_cast<uint16_t>(scale) > precision) {
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        if (writer->domain_attributes.size() <= domain_index) {
            writer->domain_attributes.resize(writer->domains.size());
        }

        impulse_writer_attr attr;
        attr.name = name;
        attr.type_code = type_code;
        attr.reserved1 = scale;
        attr.reserved2 = precision;
        attr.dimension = dimension;

        if (data && data_bytes > 0) {
            attr.data.resize(data_bytes);
            std::memcpy(attr.data.data(), data, data_bytes);
        }

        writer->domain_attributes[domain_index].push_back(std::move(attr));
        writer->domains[domain_index].attr_count = static_cast<uint16_t>(writer->domain_attributes[domain_index].size());
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_add_relation(
    impulse_writer_t* writer,
    uint16_t src_domain_id,
    uint16_t tgt_domain_id,
    uint8_t encoding_id,
    uint64_t node_count,
    uint64_t edge_count,
    uint64_t section_features,
    const void* row_offsets_data, uint64_t row_offsets_bytes,
    const void* col_indices_data, uint64_t col_indices_bytes
) {
    if (!writer || !row_offsets_data || !col_indices_data) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        impulse_writer_relation rel;
        rel.relation_id = static_cast<uint16_t>(writer->relations.size());
        rel.src_domain_id = src_domain_id;
        rel.tgt_domain_id = tgt_domain_id;
        rel.encoding_id = encoding_id;
        rel.node_id_width = (edge_count > 0 && col_indices_bytes == edge_count * 2) ? 2 : ((edge_count > 0 && col_indices_bytes == edge_count * 8) ? 8 : 4);
        rel.edge_index_width = (node_count > 0 && row_offsets_bytes == (node_count + 1) * 8) ? 8 : 4;
        rel.node_count = node_count;
        rel.edge_count = edge_count;
        rel.section_features = section_features;

        rel.row_offsets.resize(row_offsets_bytes);
        if (row_offsets_bytes > 0 && row_offsets_data != nullptr) {
            std::memcpy(rel.row_offsets.data(), row_offsets_data, row_offsets_bytes);
        }

        rel.col_indices.resize(col_indices_bytes);
        if (col_indices_bytes > 0 && col_indices_data != nullptr) {
            std::memcpy(rel.col_indices.data(), col_indices_data, col_indices_bytes);
        }

        writer->relations.push_back(std::move(rel));
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_add_relation_ex(
    impulse_writer_t* writer,
    uint16_t src_domain_id,
    uint16_t tgt_domain_id,
    uint8_t encoding_id,
    uint8_t node_id_width,
    uint8_t edge_index_width,
    uint64_t node_count,
    uint64_t edge_count,
    uint64_t section_features,
    const void* csr_row_offsets_data, uint64_t csr_row_offsets_bytes,
    const void* csr_col_indices_data, uint64_t csr_col_indices_bytes,
    const void* csc_row_offsets_data, uint64_t csc_row_offsets_bytes,
    const void* csc_col_indices_data, uint64_t csc_col_indices_bytes,
    const void* coo_src_data, uint64_t coo_src_bytes,
    const void* coo_tgt_data, uint64_t coo_tgt_bytes,
    const void* coo_edge_id_data, uint64_t coo_edge_id_bytes,
    uint8_t coo_order
) {
    if (!writer) return IMPULSE_ERR_INVALID_ARGUMENT;
    if (coo_order > IMPULSE_COO_ORDER_TGT_SRC) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        impulse_writer_relation rel;
        rel.relation_id = static_cast<uint16_t>(writer->relations.size());
        rel.src_domain_id = src_domain_id;
        rel.tgt_domain_id = tgt_domain_id;
        rel.encoding_id = encoding_id;
        rel.node_id_width = (node_id_width == 2 || node_id_width == 4 || node_id_width == 8) ? node_id_width : 4;
        rel.edge_index_width = (edge_index_width == 8) ? 8 : 4;
        rel.node_count = node_count;
        rel.edge_count = edge_count;
        rel.section_features = section_features;
        rel.coo_order = coo_order;

        if (csr_row_offsets_data && csr_row_offsets_bytes > 0) {
            rel.row_offsets.resize(csr_row_offsets_bytes);
            std::memcpy(rel.row_offsets.data(), csr_row_offsets_data, csr_row_offsets_bytes);
        }
        if (csr_col_indices_data && csr_col_indices_bytes > 0) {
            rel.col_indices.resize(csr_col_indices_bytes);
            std::memcpy(rel.col_indices.data(), csr_col_indices_data, csr_col_indices_bytes);
        }
        if (csc_row_offsets_data && csc_row_offsets_bytes > 0) {
            rel.csc_row_offsets.resize(csc_row_offsets_bytes);
            std::memcpy(rel.csc_row_offsets.data(), csc_row_offsets_data, csc_row_offsets_bytes);
            rel.section_features |= IMP_REL_FEATURE_INCLUDE_CSC;
        }
        if (csc_col_indices_data && csc_col_indices_bytes > 0) {
            rel.csc_col_indices.resize(csc_col_indices_bytes);
            std::memcpy(rel.csc_col_indices.data(), csc_col_indices_data, csc_col_indices_bytes);
            rel.section_features |= IMP_REL_FEATURE_INCLUDE_CSC;
        }
        if (coo_src_data && coo_src_bytes > 0) {
            rel.coo_src.resize(coo_src_bytes);
            std::memcpy(rel.coo_src.data(), coo_src_data, coo_src_bytes);
            rel.section_features |= IMPULSE_SECTION_FEAT_HAS_COO;
        }
        if (coo_tgt_data && coo_tgt_bytes > 0) {
            rel.coo_tgt.resize(coo_tgt_bytes);
            std::memcpy(rel.coo_tgt.data(), coo_tgt_data, coo_tgt_bytes);
            rel.section_features |= IMPULSE_SECTION_FEAT_HAS_COO;
        }
        if (coo_edge_id_data && coo_edge_id_bytes > 0) {
            rel.coo_edge_ids.resize(coo_edge_id_bytes);
            std::memcpy(rel.coo_edge_ids.data(), coo_edge_id_data, coo_edge_id_bytes);
            rel.section_features |= IMPULSE_SECTION_FEAT_COO_EXPLICIT_EDGE_IDS;
        }

        writer->relations.push_back(std::move(rel));
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_set_relation_csc_edge_ids(
    impulse_writer_t* writer,
    uint16_t relation_index,
    const void* csc_edge_id_data, uint64_t csc_edge_id_bytes
) {
    if (!writer || relation_index >= writer->relations.size()) {
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        auto& rel = writer->relations[relation_index];
        if (csc_edge_id_bytes > 0) {
            if (!csc_edge_id_data) {
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            const uint64_t ew = (rel.edge_index_width == 8u || rel.edge_index_width == 64u) ? 8ULL : 4ULL;
            if (rel.edge_count > UINT64_MAX / ew || csc_edge_id_bytes != rel.edge_count * ew) {
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            rel.csc_edge_ids.resize(csc_edge_id_bytes);
            std::memcpy(rel.csc_edge_ids.data(), csc_edge_id_data, csc_edge_id_bytes);
            rel.section_features |= IMPULSE_SECTION_FEAT_CSC_EDGE_IDS;
        } else {
            rel.csc_edge_ids.clear();
            rel.section_features &= ~IMPULSE_SECTION_FEAT_CSC_EDGE_IDS;
        }
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_set_relation_name(
    impulse_writer_t* writer,
    uint16_t relation_index,
    const char* name
) {
    if (!writer || relation_index >= writer->relations.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        writer->relations[relation_index].name = name ? name : "";
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_add_attribute(
    impulse_writer_t* writer,
    uint16_t relation_index,
    const char* name,
    uint8_t type_code,
    uint32_t dimension,
    const void* data, uint64_t data_bytes,
    const void* offsets, uint64_t offsets_bytes
) {
    if (!writer || !name || relation_index >= writer->relations.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        auto& rel = writer->relations[relation_index];

        impulse_writer_attr attr;
        attr.name = name;
        attr.type_code = type_code;
        attr.dimension = dimension;

        if (data && data_bytes > 0) {
            attr.data.resize(data_bytes);
            std::memcpy(attr.data.data(), data, data_bytes);
        }
        if (offsets && offsets_bytes > 0) {
            attr.offsets.resize(offsets_bytes);
            std::memcpy(attr.offsets.data(), offsets, offsets_bytes);
        }

        rel.attributes.push_back(std::move(attr));
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_add_attribute_decimal64(
    impulse_writer_t* writer,
    uint16_t relation_index,
    const char* name,
    uint8_t type_code,
    uint32_t dimension,
    uint16_t precision,
    uint8_t scale,
    const void* data, uint64_t data_bytes
) {
    if (!writer || !name || relation_index >= writer->relations.size()) return IMPULSE_ERR_INVALID_ARGUMENT;
    if ((type_code & 0x7Fu) != 0x15u || dimension == 0) return IMPULSE_ERR_INVALID_ARGUMENT;
    if (precision < 1u || precision > 18u || static_cast<uint16_t>(scale) > precision) {
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        auto& rel = writer->relations[relation_index];

        impulse_writer_attr attr;
        attr.name = name;
        attr.type_code = type_code;
        attr.reserved1 = scale;
        attr.reserved2 = precision;
        attr.dimension = dimension;

        if (data && data_bytes > 0) {
            attr.data.resize(data_bytes);
            std::memcpy(attr.data.data(), data, data_bytes);
        }

        rel.attributes.push_back(std::move(attr));
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_add_index(
    impulse_writer_t* writer,
    uint16_t domain_id,
    uint16_t relation_id,
    uint16_t attribute_index,
    uint8_t index_type,
    const char* index_name,
    const void* index_data, uint64_t index_bytes,
    uint64_t payload_feature_mask
) {
    if (!writer || !index_name) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        impulse_writer_index idx;
        idx.index_id = static_cast<uint32_t>(writer->indexes.size());
        idx.domain_id = domain_id;
        idx.relation_id = relation_id;
        idx.attribute_index = attribute_index;
        idx.index_type = index_type;
        idx.index_name = index_name;
        idx.payload_feature_mask = payload_feature_mask;

        if (index_data && index_bytes > 0) {
            idx.data.resize(index_bytes);
            std::memcpy(idx.data.data(), index_data, index_bytes);
        }

        writer->indexes.push_back(std::move(idx));
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_writer_set_metadata(impulse_writer_t* writer, const char* key, const char* value) {
    if (!writer || !key || !value) return IMPULSE_ERR_INVALID_ARGUMENT;
    if (std::strlen(key) > 0xFFFFu) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        writer->metadata[key] = value;
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}


impulse_status_t impulse_writer_finalize(impulse_writer_t* writer) {
    if (!writer) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {

    bool footer_catalog = (writer->global_features & IMPULSE_GLOBAL_FEAT_FOOTER_CATALOG) != 0 || (writer->write_cb != nullptr);
    if (footer_catalog) {
        writer->global_features |= IMPULSE_GLOBAL_FEAT_FOOTER_CATALOG;
    }

    // Sort relations by src_domain_id primary, tgt_domain_id secondary, relation_id tiebreaker
    // (preserves insertion stability without std::stable_sort's get_temporary_buffer),
    // and remap secondary index & virtual relation child IDs to the new order.
    std::sort(writer->relations.begin(), writer->relations.end(), [](const impulse_writer_relation& a, const impulse_writer_relation& b) {
        if (a.src_domain_id != b.src_domain_id) return a.src_domain_id < b.src_domain_id;
        if (a.tgt_domain_id != b.tgt_domain_id) return a.tgt_domain_id < b.tgt_domain_id;
        return a.relation_id < b.relation_id;
    });
    std::unordered_map<uint16_t, uint16_t> rel_id_remap;
    rel_id_remap.reserve(writer->relations.size());
    for (size_t idx = 0; idx < writer->relations.size(); ++idx) {
        rel_id_remap[writer->relations[idx].relation_id] = static_cast<uint16_t>(idx);
        writer->relations[idx].relation_id = static_cast<uint16_t>(idx);
    }
    for (auto& ie : writer->indexes) {
        if (ie.relation_id != 0xFFFFu) {
            auto it = rel_id_remap.find(ie.relation_id);
            if (it != rel_id_remap.end()) ie.relation_id = it->second;
        }
    }
    for (auto& rel : writer->relations) {
        if ((rel.section_features & IMP_REL_FEATURE_VIRTUAL) == 0) continue;
        uint16_t comp_count = 0;
        uint16_t tag_or_first = 0;
        std::memcpy(&comp_count, &rel.reserved2[0], sizeof(uint16_t));
        std::memcpy(&tag_or_first, &rel.reserved2[2], sizeof(uint16_t));
        if (comp_count == 0) continue;
        bool use_overflow = (comp_count > 10) || (tag_or_first == 0xFFFFu);
        if (use_overflow) {
            if (rel.col_indices.size() >= static_cast<size_t>(comp_count) * 2u) {
                for (uint16_t i = 0; i < comp_count; ++i) {
                    uint16_t cid = 0;
                    std::memcpy(&cid, rel.col_indices.data() + i * 2u, sizeof(uint16_t));
                    auto it = rel_id_remap.find(cid);
                    if (it != rel_id_remap.end()) {
                        uint16_t mapped = it->second;
                        std::memcpy(rel.col_indices.data() + i * 2u, &mapped, sizeof(uint16_t));
                    }
                }
            }
        } else {
            for (uint16_t i = 0; i < comp_count; ++i) {
                uint16_t cid = 0;
                std::memcpy(&cid, &rel.reserved2[2 + 2 * i], sizeof(uint16_t));
                auto it = rel_id_remap.find(cid);
                if (it != rel_id_remap.end()) {
                    uint16_t mapped = it->second;
                    std::memcpy(&rel.reserved2[2 + 2 * i], &mapped, sizeof(uint16_t));
                }
            }
        }
    }

    // 1. Build Shared String Table & String Pool
    std::vector<uint8_t> string_table;
    string_table.push_back('\0'); // Offset 0 = empty string ""
    std::unordered_map<std::string, uint32_t> string_map;
    string_map[""] = 0;

    auto get_or_add_string = [&](const std::string& str) -> uint32_t {
        if (str.empty()) return 0;
        auto it = string_map.find(str);
        if (it != string_map.end()) return it->second;
        uint32_t off = static_cast<uint32_t>(string_table.size());
        string_table.insert(string_table.end(), str.begin(), str.end());
        string_table.push_back('\0');
        string_map[str] = off;
        return off;
    };

    if (writer->domain_attributes.size() < writer->domains.size()) {
        writer->domain_attributes.resize(writer->domains.size());
    }

    // Collect all strings
    for (size_t i = 0; i < writer->domain_names.size(); ++i) {
        writer->domains[i].name_offset = get_or_add_string(writer->domain_names[i]);
        for (const auto& attr : writer->domain_attributes[i]) {
            get_or_add_string(attr.name);
        }
    }
    for (const auto& rel : writer->relations) {
        get_or_add_string(rel.name);
        for (const auto& attr : rel.attributes) {
            get_or_add_string(attr.name);
        }
    }
    for (const auto& idx : writer->indexes) {
        get_or_add_string(idx.index_name);
    }

    // Infer domain node counts from registered relations if not explicitly populated
    for (const auto& rel : writer->relations) {
        for (auto& dom : writer->domains) {
            if (dom.domain_id == rel.src_domain_id) {
                dom.node_count = std::max(dom.node_count, rel.node_count);
                break;
            }
        }
    }

    std::vector<uint8_t> dir_table;

    // String Table Header & Pool Blob
    uint32_t str_bytes = static_cast<uint32_t>(string_table.size());
    dir_table.resize(4);
    std::memcpy(dir_table.data(), &str_bytes, 4);
    dir_table.insert(dir_table.end(), string_table.begin(), string_table.end());

    align128(dir_table);

    // Pre-calculate exact Directory Table size (with 128B boundaries) so payload offsets are exact
    size_t sim_dir_pos = dir_table.size();
    for (size_t d = 0; d < writer->domains.size(); ++d) {
        sim_dir_pos += sizeof(impulse_domain_catalog_entry_t);
        sim_dir_pos += writer->domain_attributes[d].size() * sizeof(impulse_attribute_descriptor_t);
    }
    sim_dir_pos = (sim_dir_pos + 127) & ~static_cast<size_t>(127);
    for (const auto& rel : writer->relations) {
        sim_dir_pos += sizeof(impulse_relation_directory_entry_t);
        sim_dir_pos += rel.attributes.size() * sizeof(impulse_attribute_descriptor_t);
    }
    sim_dir_pos = (sim_dir_pos + 127) & ~static_cast<size_t>(127);
    sim_dir_pos += writer->indexes.size() * sizeof(impulse_index_directory_entry_t);

    size_t aligned_dir_table_len = (sim_dir_pos + 4095) & ~static_cast<size_t>(4095);

    uint64_t rel_blocks_base_offset = footer_catalog
        ? IMPULSE_DEFAULT_DATA_OFFSET
        : (IMPULSE_DEFAULT_DATA_OFFSET + aligned_dir_table_len);

    struct TempAttr {
        uint32_t name_off;
        uint64_t data_off, data_bytes;
        uint64_t offs_off, offs_bytes;
    };

    // 2A. Serialize Node Domain Blocks & Section 2.2 Domain Catalog Entries (Spec v0.10.0)
    std::vector<uint8_t> payload;
    for (size_t d = 0; d < writer->domains.size(); ++d) {
        auto& dom = writer->domains[d];
        const auto& dom_attrs = writer->domain_attributes[d];
        dom.attr_count = static_cast<uint16_t>(dom_attrs.size());
        if (dom.attr_count == 0 && dom.key_attr_index == 0) {
            dom.key_attr_index = 0xFFFF;
        }

        std::vector<TempAttr> temp_dom_attrs;
        temp_dom_attrs.reserve(dom_attrs.size());

        if (!dom_attrs.empty()) {
            align4096(payload);
            for (const auto& attr : dom_attrs) {
                TempAttr ta{};
                ta.name_off = get_or_add_string(attr.name);
                align128(payload);
                ta.data_off = rel_blocks_base_offset + payload.size();
                ta.data_bytes = attr.data.size();
                payload.insert(payload.end(), attr.data.begin(), attr.data.end());

                if (!attr.offsets.empty()) {
                    align128(payload);
                    ta.offs_off = rel_blocks_base_offset + payload.size();
                    ta.offs_bytes = attr.offsets.size();
                    payload.insert(payload.end(), attr.offsets.begin(), attr.offsets.end());
                } else {
                    ta.offs_off = 0;
                    ta.offs_bytes = 0;
                }
                temp_dom_attrs.push_back(ta);
            }
        }

        size_t pos = dir_table.size();
        dir_table.resize(pos + sizeof(dom));
        std::memcpy(dir_table.data() + pos, &dom, sizeof(dom));

        for (size_t a = 0; a < dom_attrs.size(); ++a) {
            const auto& attr = dom_attrs[a];
            const auto& ta = temp_dom_attrs[a];

            impulse_attribute_descriptor_t desc{};
            desc.name_offset = ta.name_off;
            desc.type_code = attr.type_code;
            desc.reserved1 = attr.reserved1;
            desc.reserved2 = attr.reserved2;
            desc.dimension = attr.dimension;
            desc.data_offset = ta.data_off;
            desc.data_bytes = ta.data_bytes;
            desc.offsets_offset = ta.offs_off;
            desc.offsets_bytes = ta.offs_bytes;

            dir_table.resize(dir_table.size() + sizeof(desc));
            std::memcpy(dir_table.data() + dir_table.size() - sizeof(desc), &desc, sizeof(desc));
        }
    }

    align128(dir_table);

    // 2B. Serialize Relation Blocks
    for (auto& rel : writer->relations) {
        align4096(payload);

        uint64_t csr_row_off_offset = 0;
        uint64_t csr_row_off_bytes = rel.row_offsets.size();
        if (csr_row_off_bytes > 0) {
            align128(payload);
            csr_row_off_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.row_offsets.begin(), rel.row_offsets.end());
        }

        uint64_t csr_col_idx_offset = 0;
        uint64_t csr_col_idx_bytes = rel.col_indices.size();
        if (csr_col_idx_bytes > 0) {
            align128(payload);
            csr_col_idx_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.col_indices.begin(), rel.col_indices.end());
        }

        uint64_t csc_row_off_offset = 0;
        uint64_t csc_row_off_bytes = rel.csc_row_offsets.size();
        if (csc_row_off_bytes > 0) {
            align128(payload);
            csc_row_off_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.csc_row_offsets.begin(), rel.csc_row_offsets.end());
        }

        uint64_t csc_col_idx_offset = 0;
        uint64_t csc_col_idx_bytes = rel.csc_col_indices.size();
        if (csc_col_idx_bytes > 0) {
            align128(payload);
            csc_col_idx_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.csc_col_indices.begin(), rel.csc_col_indices.end());
        }

        uint64_t csc_edge_id_offset = 0;
        uint64_t csc_edge_id_bytes = rel.csc_edge_ids.size();
        if (csc_edge_id_bytes > 0) {
            align128(payload);
            csc_edge_id_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.csc_edge_ids.begin(), rel.csc_edge_ids.end());
        }

        uint64_t coo_src_offset = 0;
        uint64_t coo_src_bytes = rel.coo_src.size();
        if (coo_src_bytes > 0) {
            align128(payload);
            coo_src_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.coo_src.begin(), rel.coo_src.end());
        }

        uint64_t coo_tgt_offset = 0;
        uint64_t coo_tgt_bytes = rel.coo_tgt.size();
        if (coo_tgt_bytes > 0) {
            align128(payload);
            coo_tgt_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.coo_tgt.begin(), rel.coo_tgt.end());
        }

        uint64_t coo_edge_id_offset = 0;
        uint64_t coo_edge_id_bytes = rel.coo_edge_ids.size();
        if (coo_edge_id_bytes > 0) {
            align128(payload);
            coo_edge_id_offset = rel_blocks_base_offset + payload.size();
            payload.insert(payload.end(), rel.coo_edge_ids.begin(), rel.coo_edge_ids.end());
        }

        std::vector<TempAttr> temp_attrs;
        temp_attrs.reserve(rel.attributes.size());

        for (auto& attr : rel.attributes) {
            TempAttr ta{};
            ta.name_off = get_or_add_string(attr.name);
            align128(payload);
            ta.data_off = rel_blocks_base_offset + payload.size();
            ta.data_bytes = attr.data.size();
            payload.insert(payload.end(), attr.data.begin(), attr.data.end());

            if (!attr.offsets.empty()) {
                align128(payload);
                ta.offs_off = rel_blocks_base_offset + payload.size();
                ta.offs_bytes = attr.offsets.size();
                payload.insert(payload.end(), attr.offsets.begin(), attr.offsets.end());
            } else {
                ta.offs_off = 0;
                ta.offs_bytes = 0;
            }
            temp_attrs.push_back(ta);
        }

        // Relation Directory Entry (192B v0.11.0)
        impulse_relation_directory_entry_t entry{};
        entry.relation_id = rel.relation_id;
        entry.src_domain_id = rel.src_domain_id;
        entry.tgt_domain_id = rel.tgt_domain_id;
        entry.encoding_id = rel.encoding_id;
        entry.node_id_width = rel.node_id_width;
        entry.edge_index_width = rel.edge_index_width;
        entry.name_offset = get_or_add_string(rel.name);
        entry.node_count = rel.node_count;
        entry.edge_count = rel.edge_count;
        uint64_t sec_feats = rel.section_features;
        if (!rel.attributes.empty()) sec_feats |= 0x02ULL; // IMP_REL_FEATURE_WEIGHTED
        if (csc_row_off_bytes > 0 || csc_col_idx_bytes > 0) sec_feats |= IMP_REL_FEATURE_INCLUDE_CSC;
        if (coo_src_bytes > 0 || coo_tgt_bytes > 0) sec_feats |= IMPULSE_SECTION_FEAT_HAS_COO;
        if (coo_edge_id_bytes > 0) sec_feats |= IMPULSE_SECTION_FEAT_COO_EXPLICIT_EDGE_IDS;
        if (csc_edge_id_bytes > 0) sec_feats |= IMPULSE_SECTION_FEAT_CSC_EDGE_IDS;
        // Auto-detect CSR_SORTED (strictly ascending unique targets per row) and NO_SELF_LOOPS
        // in a single O(V + E) pass over raw CSR buffers (zero extra RAM).
        if (!rel.row_offsets.empty() && (rel.encoding_id == 0u || rel.encoding_id == 1u)) {
            const size_t eidx_w = (rel.edge_index_width == 8u) ? 8u : 4u;
            const size_t nid_w = (rel.node_id_width == 2u || rel.node_id_width == 8u) ? rel.node_id_width : 4u;
            if (rel.row_offsets.size() >= (static_cast<size_t>(rel.node_count) + 1u) * eidx_w &&
                rel.col_indices.size() >= static_cast<size_t>(rel.edge_count) * nid_w) {
                auto rd_off = [&](uint64_t idx) noexcept -> uint64_t {
                    if (eidx_w == 8u) { uint64_t v = 0; std::memcpy(&v, rel.row_offsets.data() + idx * 8u, 8u); return v; }
                    uint32_t v = 0; std::memcpy(&v, rel.row_offsets.data() + idx * 4u, 4u); return v;
                };
                auto rd_tgt = [&](uint64_t idx) noexcept -> uint64_t {
                    if (nid_w == 2u) { uint16_t v = 0; std::memcpy(&v, rel.col_indices.data() + idx * 2u, 2u); return v; }
                    if (nid_w == 8u) { uint64_t v = 0; std::memcpy(&v, rel.col_indices.data() + idx * 8u, 8u); return v; }
                    uint32_t v = 0; std::memcpy(&v, rel.col_indices.data() + idx * 4u, 4u); return v;
                };
                bool sorted_unique = true;
                bool no_self = true;
                const bool same_dom = (rel.src_domain_id == rel.tgt_domain_id);
                for (uint64_t u = 0; u < rel.node_count && (sorted_unique || no_self); ++u) {
                    const uint64_t e0 = rd_off(u);
                    const uint64_t e1 = rd_off(u + 1u);
                    if (e0 > e1 || e1 > rel.edge_count) { sorted_unique = false; no_self = false; break; }
                    for (uint64_t e = e0; e < e1; ++e) {
                        const uint64_t v = rd_tgt(e);
                        if (same_dom && v == u) no_self = false;
                        if (e > e0 && v <= rd_tgt(e - 1u)) sorted_unique = false;
                    }
                }
                if (sorted_unique) sec_feats |= IMPULSE_SECTION_FEAT_CSR_SORTED;
                if (no_self) sec_feats |= IMPULSE_SECTION_FEAT_NO_SELF_LOOPS;
            }
        }
        entry.section_features = sec_feats;
        entry.csr_row_off_offset = csr_row_off_offset;
        entry.csr_row_off_bytes = csr_row_off_bytes;
        entry.csr_col_idx_offset = csr_col_idx_offset;
        entry.csr_col_idx_bytes = csr_col_idx_bytes;
        entry.csc_row_off_offset = csc_row_off_offset;
        entry.csc_row_off_bytes = csc_row_off_bytes;
        entry.csc_col_idx_offset = csc_col_idx_offset;
        entry.csc_col_idx_bytes = csc_col_idx_bytes;
        entry.attr_count = static_cast<uint16_t>(rel.attributes.size());
        std::memcpy(entry.reserved2, rel.reserved2, sizeof(entry.reserved2));
        entry.coo_src_offset = coo_src_offset;
        entry.coo_src_bytes = coo_src_bytes;
        entry.coo_tgt_offset = coo_tgt_offset;
        entry.coo_tgt_bytes = coo_tgt_bytes;
        entry.coo_edge_id_offset = coo_edge_id_offset;
        entry.coo_edge_id_bytes = coo_edge_id_bytes;
        entry.coo_order = rel.coo_order;
        entry.csc_edge_id_offset = csc_edge_id_offset;

        dir_table.resize(dir_table.size() + sizeof(entry));
        std::memcpy(dir_table.data() + dir_table.size() - sizeof(entry), &entry, sizeof(entry));

        for (size_t a = 0; a < rel.attributes.size(); ++a) {
            const auto& attr = rel.attributes[a];
            const auto& ta = temp_attrs[a];

            impulse_attribute_descriptor_t desc{};
            desc.name_offset = ta.name_off;
            desc.type_code = attr.type_code;
            desc.reserved1 = attr.reserved1;
            desc.reserved2 = attr.reserved2;
            desc.dimension = attr.dimension;
            desc.data_offset = ta.data_off;
            desc.data_bytes = ta.data_bytes;
            desc.offsets_offset = ta.offs_off;
            desc.offsets_bytes = ta.offs_bytes;

            dir_table.resize(dir_table.size() + sizeof(desc));
            std::memcpy(dir_table.data() + dir_table.size() - sizeof(desc), &desc, sizeof(desc));
        }
    }

    // Serialize Secondary Index Directory Entries and Payload Data
    align128(dir_table);
    for (auto& idx : writer->indexes) {
        uint64_t data_off = 0;
        uint64_t data_bytes = idx.data.size();
        if (data_bytes > 0) {
            align128(payload);
            data_off = rel_blocks_base_offset + payload.size();
            if (idx.index_type == 8 && idx.data.size() >= 64) { // Vamana ANN relative offset fixup
                uint64_t rel_adj = 0;
                std::memcpy(&rel_adj, idx.data.data() + 40, 8);
                uint64_t abs_adj = (rel_adj == 0) ? (data_off + 128) : ((rel_adj < idx.data.size()) ? (data_off + rel_adj) : rel_adj);
                std::memcpy(idx.data.data() + 40, &abs_adj, 8);

                uint64_t rel_quant = 0;
                std::memcpy(&rel_quant, idx.data.data() + 56, 8);
                if (rel_quant > 0 && rel_quant < idx.data.size()) {
                    uint64_t abs_quant = data_off + rel_quant;
                    std::memcpy(idx.data.data() + 56, &abs_quant, 8);
                }
            }
            payload.insert(payload.end(), idx.data.begin(), idx.data.end());
        }

        impulse_index_directory_entry_t entry{};
        entry.index_id = idx.index_id;
        entry.domain_id = idx.domain_id;
        entry.relation_id = idx.relation_id;
        entry.attribute_index = idx.attribute_index;
        entry.index_type = idx.index_type;
        entry.name_offset = get_or_add_string(idx.index_name);
        entry.data_offset = data_off;
        entry.data_bytes = data_bytes;
        entry.payload_feature_mask = idx.payload_feature_mask;

        dir_table.resize(dir_table.size() + sizeof(entry));
        std::memcpy(dir_table.data() + dir_table.size() - sizeof(entry), &entry, sizeof(entry));
    }

    dir_table.resize(aligned_dir_table_len, 0x00);

    std::vector<uint8_t> footer_payload;
    uint64_t footer_dir_offset = 0;
    uint64_t footer_dir_bytes = 0;

    if (footer_catalog) {
        align4096(payload);
        footer_dir_offset = IMPULSE_DEFAULT_DATA_OFFSET + payload.size();
        footer_dir_bytes = dir_table.size();
        footer_payload.insert(footer_payload.end(), dir_table.begin(), dir_table.end());
    } else {
        std::vector<uint8_t> combined;
        combined.insert(combined.end(), dir_table.begin(), dir_table.end());
        combined.insert(combined.end(), payload.begin(), payload.end());
        payload = std::move(combined);
    }

    // 3. Serialize Footer Block at EOF
    align4096(footer_payload);
    size_t footer_start = footer_payload.size();

    // Metadata Stream
    uint32_t meta_count = static_cast<uint32_t>(writer->metadata.size());
    size_t mpos = footer_payload.size();
    footer_payload.resize(mpos + 4);
    std::memcpy(footer_payload.data() + mpos, &meta_count, 4);

    for (const auto& kv : writer->metadata) {
        uint16_t klen = static_cast<uint16_t>(kv.first.size());
        uint32_t vlen = static_cast<uint32_t>(kv.second.size());
        size_t pos = footer_payload.size();
        footer_payload.resize(pos + 2 + klen + 4 + vlen);
        uint8_t* ptr = footer_payload.data() + pos;
        std::memcpy(ptr, &klen, 2); ptr += 2;
        std::memcpy(ptr, kv.first.data(), klen); ptr += klen;
        std::memcpy(ptr, &vlen, 4); ptr += 4;
        std::memcpy(ptr, kv.second.data(), vlen);
    }

    // 16-Byte Footer Trailer
    uint64_t footer_len = static_cast<uint64_t>(footer_payload.size() + 16 - footer_start);
    impulse_footer_trailer_t trailer;
    trailer.footer_length = footer_len;
    trailer.spec_version = IMPULSE_SPEC_VERSION_PACKED;
    trailer.footer_magic = IMPULSE_MAGIC;

    mpos = footer_payload.size();
    footer_payload.resize(mpos + sizeof(trailer));
    std::memcpy(footer_payload.data() + mpos, &trailer, sizeof(trailer));

    // 4. Build Header Page 0 (4096 Bytes)
    impulse_snapshot_header_t header{};
    header.magic = IMPULSE_MAGIC;
    header.version = IMPULSE_SPEC_VERSION_PACKED;
    header.data_offset = IMPULSE_DEFAULT_DATA_OFFSET;
    header.domain_count = static_cast<uint16_t>(writer->domains.size());
    header.relation_count = static_cast<uint16_t>(writer->relations.size());
    header.index_count = static_cast<uint16_t>(writer->indexes.size());
    header.timestamp_ms = 1700000000000ULL;
    header.required_features = writer->global_features;
    header.footer_directory_offset = footer_dir_offset;
    header.footer_directory_bytes = footer_dir_bytes;

    const uint8_t* header_raw = reinterpret_cast<const uint8_t*>(&header);
    header.header_checksum = compute_crc16(header_raw, 0x3E);

    if (writer->write_cb) {
        if (writer->write_cb(reinterpret_cast<const void*>(&header), sizeof(header), writer->user_data) != 0) {
            g_last_error = "Write callback returned error for header";
            return IMPULSE_ERR_IO_FAILURE;
        }
        if (!payload.empty()) {
            if (writer->write_cb(payload.data(), payload.size(), writer->user_data) != 0) {
                g_last_error = "Write callback returned error for relation payload";
                return IMPULSE_ERR_IO_FAILURE;
            }
        }
        if (!footer_payload.empty()) {
            if (writer->write_cb(footer_payload.data(), footer_payload.size(), writer->user_data) != 0) {
                g_last_error = "Write callback returned error for footer payload";
                return IMPULSE_ERR_IO_FAILURE;
            }
        }
        return IMPULSE_OK;
    } else {
        std::ofstream ofs(writer->output_path, std::ios::binary);
        if (!ofs) {
            g_last_error = "Failed to create output snapshot file";
            return IMPULSE_ERR_IO_FAILURE;
        }

        ofs.write(reinterpret_cast<const char*>(&header), sizeof(header));
        if (!payload.empty()) {
            ofs.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        }
        if (!footer_payload.empty()) {
            ofs.write(reinterpret_cast<const char*>(footer_payload.data()), footer_payload.size());
        }
        ofs.flush();
        if (!ofs.good()) {
            g_last_error = "Failed to write output snapshot file";
            return IMPULSE_ERR_IO_FAILURE;
        }
        return IMPULSE_OK;
    }
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

void impulse_writer_destroy(impulse_writer_t* writer) {
    delete writer;
}

impulse_delta_layer_t* impulse_delta_layer_create(uint16_t src_domain_id, uint16_t tgt_domain_id, const char* relation_name) {
    try {
        auto dl = std::make_unique<impulse_delta_layer_t>();
        dl->src_domain_id = src_domain_id;
        dl->tgt_domain_id = tgt_domain_id;
        dl->relation_name = relation_name ? relation_name : "";
        return dl.release();
    } IMPULSE_C_ABI_CATCH_PTR()
}

impulse_status_t impulse_delta_layer_add_edge(impulse_delta_layer_t* delta, uint64_t src_node, uint64_t tgt_node) {
    if (!delta) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        std::unique_lock<std::shared_mutex> lock(delta->mutex);
        delta->tombstones.erase({src_node, tgt_node});
        delta->additions[src_node].push_back(tgt_node);
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_delta_layer_tombstone_edge(impulse_delta_layer_t* delta, uint64_t src_node, uint64_t tgt_node) {
    if (!delta) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        std::unique_lock<std::shared_mutex> lock(delta->mutex);
        delta->tombstones.insert({src_node, tgt_node});
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

bool impulse_delta_layer_is_tombstoned(const impulse_delta_layer_t* delta, uint64_t src_node, uint64_t tgt_node) {
    if (!delta) return false;
    std::shared_lock<std::shared_mutex> lock(delta->mutex);
    return delta->tombstones.find({src_node, tgt_node}) != delta->tombstones.end();
}

void impulse_delta_layer_destroy(impulse_delta_layer_t* delta) {
    delete delta;
}

static impulse_status_t populate_writer_from_snapshot(
    const impulse_snapshot_t* base_snapshot,
    impulse_delta_layer_t** deltas,
    size_t delta_count,
    impulse_writer_t* writer,
    std::vector<std::vector<uint8_t>>& owned_buffers
) {
    const uint8_t* raw = static_cast<const uint8_t*>(base_snapshot->mmap_ptr);

    for (size_t i = 0; i < base_snapshot->domains.size(); ++i) {
        const auto& dom = base_snapshot->domains[i];
        const auto& name = base_snapshot->domain_names[i];
        impulse_status_t st = impulse_writer_add_domain(writer, dom.domain_id, dom.key_type, name.c_str());
        if (st != IMPULSE_OK) return st;
        st = impulse_writer_set_domain_node_count(writer, static_cast<uint16_t>(i), dom.node_count);
        if (st != IMPULSE_OK) return st;
        if (dom.dense_id_width == 2 || dom.dense_id_width == 4 || dom.dense_id_width == 8) {
            st = impulse_writer_set_domain_dense_id_width(writer, static_cast<uint16_t>(i), dom.dense_id_width);
            if (st != IMPULSE_OK) return st;
        }
        st = impulse_writer_set_domain_key_attr(writer, static_cast<uint16_t>(i), dom.key_attr_index);
        if (st != IMPULSE_OK) return st;
        if (i < base_snapshot->domain_attributes.size()) {
            const auto& dattrs = base_snapshot->domain_attributes[i];
            const auto& dnames = base_snapshot->domain_attribute_names[i];
            for (size_t a = 0; a < dattrs.size(); ++a) {
                const auto& attr = dattrs[a];
                st = impulse_writer_add_domain_attribute(
                    writer,
                    static_cast<uint16_t>(i),
                    dnames[a].c_str(),
                    attr.type_code,
                    attr.dimension,
                    (attr.data_offset > 0) ? (raw + attr.data_offset) : nullptr,
                    attr.data_bytes,
                    (attr.offsets_offset > 0) ? (raw + attr.offsets_offset) : nullptr,
                    attr.offsets_bytes
                );
                if (st != IMPULSE_OK) return st;
                if (!writer->domain_attributes[i].empty()) {
                    writer->domain_attributes[i].back().reserved1 = attr.reserved1;
                    writer->domain_attributes[i].back().reserved2 = attr.reserved2;
                }
            }
        }
    }

    auto find_writer_domain_idx = [&](uint16_t dom_id) -> size_t {
        for (size_t di = 0; di < writer->domains.size(); ++di) {
            if (writer->domains[di].domain_id == dom_id) return di;
        }
        return SIZE_MAX;
    };

    auto can_expand_domain = [&](uint16_t dom_id, uint64_t required_nodes, size_t mutating_rel_idx) -> bool {
        const size_t di = find_writer_domain_idx(dom_id);
        if (di == SIZE_MAX) return writer->domains.empty();
        if (required_nodes <= writer->domains[di].node_count) return true;
        if (di < writer->domain_attributes.size() && !writer->domain_attributes[di].empty()) {
            return false;
        }
        const uint8_t dw = writer->domains[di].dense_id_width;
        if ((dw == 2 && required_nodes > 0x10000ULL) || (dw == 4 && required_nodes > 0x100000000ULL)) {
            return false;
        }
        for (size_t r2 = 0; r2 < base_snapshot->relations.size(); ++r2) {
            if (r2 == mutating_rel_idx) continue;
            const auto& other = base_snapshot->relations[r2];
            if (other.tgt_domain_id == dom_id && (other.csc_row_off_bytes > 0 || other.csc_col_idx_bytes > 0)) {
                return false;
            }
        }
        return true;
    };

    std::vector<bool> mutated_relations(base_snapshot->relations.size(), false);
    for (size_t r = 0; r < base_snapshot->relations.size(); ++r) {
        const auto& rel = base_snapshot->relations[r];
        const std::string rel_name = (r < base_snapshot->relation_names.size()) ? base_snapshot->relation_names[r] : "";

        // Collect matching deltas for this relation
        std::vector<impulse_delta_layer_t*> matching_deltas;
        if (deltas && delta_count > 0) {
            for (size_t d = 0; d < delta_count; ++d) {
                impulse_delta_layer_t* dl = deltas[d];
                if (!dl) continue;
                if (dl->src_domain_id == rel.src_domain_id &&
                    dl->tgt_domain_id == rel.tgt_domain_id &&
                    (dl->relation_name.empty() || rel_name.empty() || dl->relation_name == rel_name)) {
                    std::shared_lock<std::shared_mutex> lk(dl->mutex);
                    if (!dl->tombstones.empty() || !dl->additions.empty()) {
                        matching_deltas.push_back(dl);
                    }
                }
            }
        }

        const bool is_v09 = (base_snapshot->header.version < 10);
        const bool is_virtual = !is_v09 && ((rel.section_features & IMP_REL_FEATURE_VIRTUAL) != 0);
        const uint64_t base_sec_feats = is_v09 ? 0ULL : rel.section_features;
        bool edges_mutated = false;

        impulse_status_t rel_st = IMPULSE_OK;
        if (matching_deltas.empty() || is_virtual) {
            const void* csr_row_ptr = (rel.csr_row_off_offset > 0 && rel.csr_row_off_bytes > 0) ? (raw + rel.csr_row_off_offset) : nullptr;
            const void* csr_col_ptr = (rel.csr_col_idx_offset > 0 && rel.csr_col_idx_bytes > 0) ? (raw + rel.csr_col_idx_offset) : nullptr;
            const void* csc_row_ptr = (!is_virtual && rel.csc_row_off_offset > 0 && rel.csc_row_off_bytes > 0) ? (raw + rel.csc_row_off_offset) : nullptr;
            const void* csc_col_ptr = (!is_virtual && rel.csc_col_idx_offset > 0 && rel.csc_col_idx_bytes > 0) ? (raw + rel.csc_col_idx_offset) : nullptr;
            const void* coo_src_ptr = (!is_virtual && rel.coo_src_offset > 0 && rel.coo_src_bytes > 0) ? (raw + rel.coo_src_offset) : nullptr;
            const void* coo_tgt_ptr = (!is_virtual && rel.coo_tgt_offset > 0 && rel.coo_tgt_bytes > 0) ? (raw + rel.coo_tgt_offset) : nullptr;
            const void* coo_eid_ptr = (!is_virtual && rel.coo_edge_id_offset > 0 && rel.coo_edge_id_bytes > 0) ? (raw + rel.coo_edge_id_offset) : nullptr;
            uint8_t nw = (rel.node_id_width == 2 || rel.node_id_width == 16) ? 2 : ((rel.node_id_width == 8 || rel.node_id_width == 64) ? 8 : 4);
            uint8_t ew = (rel.edge_index_width == 8 || rel.edge_index_width == 64) ? 8 : 4;
            rel_st = impulse_writer_add_relation_ex(
                writer, rel.src_domain_id, rel.tgt_domain_id, rel.encoding_id,
                nw, ew, rel.node_count, rel.edge_count, base_sec_feats,
                csr_row_ptr, rel.csr_row_off_bytes,
                csr_col_ptr, rel.csr_col_idx_bytes,
                csc_row_ptr, is_virtual ? 0 : rel.csc_row_off_bytes,
                csc_col_ptr, is_virtual ? 0 : rel.csc_col_idx_bytes,
                coo_src_ptr, is_virtual ? 0 : rel.coo_src_bytes,
                coo_tgt_ptr, is_virtual ? 0 : rel.coo_tgt_bytes,
                coo_eid_ptr, is_virtual ? 0 : rel.coo_edge_id_bytes,
                is_virtual ? 0 : rel.coo_order
            );
            if (rel_st == IMPULSE_OK && !is_virtual &&
                (rel.section_features & IMPULSE_SECTION_FEAT_CSC_EDGE_IDS) != 0ULL &&
                rel.csc_edge_id_offset > 0 && rel.edge_count > 0) {
                rel_st = impulse_writer_set_relation_csc_edge_ids(
                    writer, static_cast<uint16_t>(r),
                    raw + rel.csc_edge_id_offset,
                    rel.edge_count * static_cast<uint64_t>(ew));
            }
        } else {
            // Merge base CSR or flat M:1/1:1 topology with matching delta tombstones and additions
            edges_mutated = true;
            const bool is_edge64 = (rel.edge_index_width == 8 || rel.edge_index_width == 64);
            uint8_t eff_tgt_w = rel.node_id_width ? rel.node_id_width : 4;
            if (base_snapshot->header.version >= 11) {
                const auto* tgt_dom = base_snapshot->find_domain_entry(rel.tgt_domain_id);
                if (tgt_dom && tgt_dom->dense_id_width != 0) {
                    eff_tgt_w = tgt_dom->dense_id_width;
                }
            }
            const bool is_node16 = (eff_tgt_w == 2 || eff_tgt_w == 16);
            const bool is_node64 = (eff_tgt_w == 8 || eff_tgt_w == 64);
            const size_t base_edge_w = is_edge64 ? 8 : 4;
            const size_t base_node_w = is_node16 ? 2 : (is_node64 ? 8 : 4);
            const uint64_t mult = is_v09 ? 0ULL : ((rel.section_features >> 3) & 0x3ULL);
            const bool is_flat_fwd = ((mult == 1ULL || mult == 3ULL) &&
                                      rel.csr_row_off_offset == 0 && rel.csr_row_off_bytes == 0 &&
                                      rel.csr_col_idx_offset > 0 && rel.csr_col_idx_bytes > 0);
            if (rel.encoding_id == 3 ||
                (rel.edge_count > 0 && !is_flat_fwd && (rel.csr_row_off_offset == 0 || rel.csr_col_idx_offset == 0))) {
                return IMPULSE_ERR_UNSUPPORTED_SECTION_FEATURE;
            }
            const uint64_t max_sentinel = is_node16 ? 0xFFFFULL : (is_node64 ? UINT64_MAX : 0xFFFFFFFFULL);
            const uint64_t num_base_rows = (rel.csr_row_off_offset > 0) ? (rel.csr_row_off_bytes / base_edge_w) : 0;
            const uint64_t num_base_cols = (rel.csr_col_idx_offset > 0) ? (rel.csr_col_idx_bytes / base_node_w) : 0;
            auto read_base_row = [&](uint64_t idx) -> uint64_t {
                return is_edge64 ? reinterpret_cast<const uint64_t*>(raw + rel.csr_row_off_offset)[idx]
                                 : reinterpret_cast<const uint32_t*>(raw + rel.csr_row_off_offset)[idx];
            };
            auto read_base_col = [&](uint64_t idx) -> uint64_t {
                return is_node16 ? reinterpret_cast<const uint16_t*>(raw + rel.csr_col_idx_offset)[idx]
                                 : (is_node64 ? reinterpret_cast<const uint64_t*>(raw + rel.csr_col_idx_offset)[idx]
                                              : reinterpret_cast<const uint32_t*>(raw + rel.csr_col_idx_offset)[idx]);
            };

            uint8_t eff_src_w = rel.node_id_width ? rel.node_id_width : 4;
            if (base_snapshot->header.version >= 11) {
                const auto* src_dom = base_snapshot->find_domain_entry(rel.src_domain_id);
                if (src_dom && src_dom->dense_id_width != 0) {
                    eff_src_w = src_dom->dense_id_width;
                }
            }
            const bool is_src16 = (eff_src_w == 2 || eff_src_w == 16);
            const bool is_src64 = (eff_src_w == 8 || eff_src_w == 64);

            uint64_t new_node_count = rel.node_count;
            for (auto* dl : matching_deltas) {
                std::shared_lock<std::shared_mutex> lk(dl->mutex);
                for (const auto& kv : dl->additions) {
                    if (kv.first >= UINT64_MAX - 1) return IMPULSE_ERR_INVALID_ARGUMENT;
                    if ((is_src16 && kv.first > 0xFFFFULL) || (!is_src64 && !is_src16 && kv.first > UINT32_MAX)) {
                        return IMPULSE_ERR_INVALID_ARGUMENT;
                    }
                    if (kv.first + 1 > new_node_count) new_node_count = kv.first + 1;
                }
            }
            if (new_node_count >= (std::numeric_limits<size_t>::max() / sizeof(uint64_t))) {
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            if (!can_expand_domain(rel.src_domain_id, new_node_count, r)) {
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            std::vector<uint64_t> merged_rows64(static_cast<size_t>(new_node_count) + 1, 0);
            std::vector<uint64_t> merged_cols64;
            merged_cols64.reserve(static_cast<size_t>(rel.edge_count));

            auto is_tomb = [&](uint64_t u, uint64_t v) {
                for (auto* dl : matching_deltas) {
                    std::shared_lock<std::shared_mutex> lk(dl->mutex);
                    if (dl->tombstones.find({u, v}) != dl->tombstones.end()) return true;
                }
                return false;
            };

            uint64_t max_tgt_seen = 0;
            bool has_any_tgt = false;
            for (uint64_t u = 0; u < new_node_count; ++u) {
                merged_rows64[static_cast<size_t>(u)] = merged_cols64.size();
                if (u < rel.node_count) {
                    if (is_flat_fwd) {
                        if (u < num_base_cols) {
                            uint64_t v = read_base_col(u);
                            if (v != max_sentinel && !is_tomb(u, v)) {
                                merged_cols64.push_back(v);
                                if (!has_any_tgt || v > max_tgt_seen) { max_tgt_seen = v; has_any_tgt = true; }
                            }
                        }
                    } else if (rel.csr_row_off_offset > 0 && u + 1 < num_base_rows && rel.csr_col_idx_offset > 0) {
                        uint64_t start = read_base_row(u);
                        uint64_t end = read_base_row(u + 1);
                        if (end > num_base_cols) end = num_base_cols;
                        for (uint64_t e = start; e < end; ++e) {
                            uint64_t v = read_base_col(e);
                            if (!is_tomb(u, v)) {
                                merged_cols64.push_back(v);
                                if (!has_any_tgt || v > max_tgt_seen) { max_tgt_seen = v; has_any_tgt = true; }
                            }
                        }
                    }
                }
                for (auto* dl : matching_deltas) {
                    std::vector<uint64_t> added_targets;
                    {
                        std::shared_lock<std::shared_mutex> lk(dl->mutex);
                        auto it = dl->additions.find(u);
                        if (it != dl->additions.end()) {
                            added_targets = it->second;
                        }
                    }
                    for (uint64_t v : added_targets) {
                        if (!is_tomb(u, v)) {
                            merged_cols64.push_back(v);
                            if (!has_any_tgt || v > max_tgt_seen) { max_tgt_seen = v; has_any_tgt = true; }
                        }
                    }
                }
            }
            merged_rows64[static_cast<size_t>(new_node_count)] = merged_cols64.size();

            if (!is_edge64 && merged_cols64.size() > UINT32_MAX) {
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            if (has_any_tgt) {
                if ((is_node16 && max_tgt_seen > 0xFFFFULL) || (!is_node64 && !is_node16 && max_tgt_seen > UINT32_MAX)) {
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                if (max_tgt_seen == UINT64_MAX) return IMPULSE_ERR_INVALID_ARGUMENT;
                const size_t tgt_di = find_writer_domain_idx(rel.tgt_domain_id);
                if (tgt_di != SIZE_MAX && max_tgt_seen + 1 > writer->domains[tgt_di].node_count) {
                    if (!can_expand_domain(rel.tgt_domain_id, max_tgt_seen + 1, r)) {
                        return IMPULSE_ERR_INVALID_ARGUMENT;
                    }
                    writer->domains[tgt_di].node_count = max_tgt_seen + 1;
                }
            }

            owned_buffers.emplace_back(merged_rows64.size() * base_edge_w);
            if (is_edge64) {
                std::memcpy(owned_buffers.back().data(), merged_rows64.data(), owned_buffers.back().size());
            } else {
                auto* dst = reinterpret_cast<uint32_t*>(owned_buffers.back().data());
                for (size_t i = 0; i < merged_rows64.size(); ++i) dst[i] = static_cast<uint32_t>(merged_rows64[i]);
            }
            const void* row_ptr = owned_buffers.back().data();
            const uint64_t row_bytes = owned_buffers.back().size();

            owned_buffers.emplace_back(merged_cols64.size() * base_node_w);
            if (!merged_cols64.empty()) {
                if (is_node16) {
                    auto* dst = reinterpret_cast<uint16_t*>(owned_buffers.back().data());
                    for (size_t i = 0; i < merged_cols64.size(); ++i) dst[i] = static_cast<uint16_t>(merged_cols64[i]);
                } else if (is_node64) {
                    std::memcpy(owned_buffers.back().data(), merged_cols64.data(), owned_buffers.back().size());
                } else {
                    auto* dst = reinterpret_cast<uint32_t*>(owned_buffers.back().data());
                    for (size_t i = 0; i < merged_cols64.size(); ++i) dst[i] = static_cast<uint32_t>(merged_cols64[i]);
                }
            }
            const void* col_ptr = owned_buffers.back().empty() ? nullptr : owned_buffers.back().data();
            const uint64_t col_bytes = owned_buffers.back().size();

            uint64_t sec_feats = base_sec_feats & ~(IMP_REL_FEATURE_INCLUDE_CSC | IMP_REL_FEATURE_WEIGHTED |
                                                    (0x3ULL << 3) | IMPULSE_SECTION_FEAT_HAS_COO |
                                                    IMPULSE_SECTION_FEAT_COO_EXPLICIT_EDGE_IDS);
            rel_st = impulse_writer_add_relation_ex(
                writer, rel.src_domain_id, rel.tgt_domain_id, rel.encoding_id,
                static_cast<uint8_t>(base_node_w), static_cast<uint8_t>(base_edge_w),
                new_node_count, static_cast<uint64_t>(merged_cols64.size()), sec_feats,
                row_ptr, row_bytes,
                col_ptr, col_bytes,
                nullptr, 0, nullptr, 0,
                nullptr, 0, nullptr, 0, nullptr, 0, 0
            );
        }
        if (rel_st != IMPULSE_OK) return rel_st;
        if (!writer->relations.empty()) {
            writer->relations.back().name = rel_name;
            if (is_virtual) {
                std::memcpy(writer->relations.back().reserved2, rel.reserved2, sizeof(rel.reserved2));
            }
        }

        mutated_relations[r] = edges_mutated;

        if (!edges_mutated && r < base_snapshot->relation_attributes.size() && r < writer->relations.size()) {
            const auto& rattrs = base_snapshot->relation_attributes[r];
            const auto& rnames = base_snapshot->relation_attribute_names[r];
            for (size_t a = 0; a < rattrs.size(); ++a) {
                const auto& attr = rattrs[a];
                impulse_status_t ast = impulse_writer_add_attribute(
                    writer,
                    static_cast<uint16_t>(r),
                    rnames[a].c_str(),
                    attr.type_code,
                    attr.dimension,
                    (attr.data_offset > 0) ? (raw + attr.data_offset) : nullptr,
                    attr.data_bytes,
                    (attr.offsets_offset > 0) ? (raw + attr.offsets_offset) : nullptr,
                    attr.offsets_bytes
                );
                if (ast != IMPULSE_OK) return ast;
                if (!writer->relations[r].attributes.empty()) {
                    writer->relations[r].attributes.back().reserved1 = attr.reserved1;
                    writer->relations[r].attributes.back().reserved2 = attr.reserved2;
                }
            }
        }
    }

    for (size_t idx = 0; idx < base_snapshot->indexes.size(); ++idx) {
        const auto& ie = base_snapshot->indexes[idx];
        if (ie.relation_id != 0xFFFFu && ie.relation_id < mutated_relations.size() && mutated_relations[ie.relation_id]) {
            continue;
        }
        const char* iname = (idx < base_snapshot->index_names.size()) ? base_snapshot->index_names[idx].c_str() : "";
        const void* idata = (ie.data_offset > 0 && ie.data_bytes > 0) ? (raw + ie.data_offset) : nullptr;
        if (ie.index_type == 8 && idata != nullptr && ie.data_bytes >= 64) {
            owned_buffers.emplace_back(static_cast<size_t>(ie.data_bytes));
            std::memcpy(owned_buffers.back().data(), idata, static_cast<size_t>(ie.data_bytes));
            uint64_t abs_adj = 0;
            uint64_t abs_quant = 0;
            std::memcpy(&abs_adj, owned_buffers.back().data() + 40, 8);
            std::memcpy(&abs_quant, owned_buffers.back().data() + 56, 8);
            if (abs_adj >= ie.data_offset && abs_adj < ie.data_offset + ie.data_bytes) {
                uint64_t rel_adj = abs_adj - ie.data_offset;
                std::memcpy(owned_buffers.back().data() + 40, &rel_adj, 8);
            }
            if (abs_quant >= ie.data_offset && abs_quant < ie.data_offset + ie.data_bytes) {
                uint64_t rel_quant = abs_quant - ie.data_offset;
                std::memcpy(owned_buffers.back().data() + 56, &rel_quant, 8);
            }
            idata = owned_buffers.back().data();
        }
        impulse_status_t ist = impulse_writer_add_index(
            writer,
            ie.domain_id,
            ie.relation_id,
            ie.attribute_index,
            ie.index_type,
            iname,
            idata,
            ie.data_bytes,
            ie.payload_feature_mask
        );
        if (ist != IMPULSE_OK) return ist;
    }

    for (const auto& kv : base_snapshot->metadata_entries) {
        impulse_status_t mst = impulse_writer_set_metadata(writer, kv.first.c_str(), kv.second.c_str());
        if (mst != IMPULSE_OK) return mst;
    }
    return IMPULSE_OK;
}

impulse_status_t impulse_snapshot_compact_to_file(
    const impulse_snapshot_t* base_snapshot,
    impulse_delta_layer_t** deltas,
    size_t delta_count,
    const char* output_file_path
) {
    if (!base_snapshot || !output_file_path) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        uint64_t gfeat = 0;
        if (base_snapshot->header.version >= 9 && base_snapshot->header.version <= 11) {
            gfeat = base_snapshot->header.required_features & ~IMPULSE_GLOBAL_FEAT_CRYPTO_SIGNED;
        }
        std::unique_ptr<impulse_writer_t, decltype(&impulse_writer_destroy)> writer(
            impulse_writer_create(output_file_path, gfeat), &impulse_writer_destroy);
        if (!writer) return IMPULSE_ERR_IO_FAILURE;

        std::vector<std::vector<uint8_t>> owned_buffers;
        impulse_status_t pop_st = populate_writer_from_snapshot(base_snapshot, deltas, delta_count, writer.get(), owned_buffers);
        if (pop_st != IMPULSE_OK) return pop_st;

        return impulse_writer_finalize(writer.get());
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}

impulse_status_t impulse_snapshot_compact_to_stream(
    const impulse_snapshot_t* base_snapshot,
    impulse_delta_layer_t** deltas,
    size_t delta_count,
    impulse_write_fn write_cb,
    void* user_data
) {
    if (!base_snapshot || !write_cb) return IMPULSE_ERR_INVALID_ARGUMENT;
    try {
        uint64_t gfeat = IMPULSE_GLOBAL_FEAT_FOOTER_CATALOG;
        if (base_snapshot->header.version >= 9 && base_snapshot->header.version <= 11) {
            gfeat |= (base_snapshot->header.required_features & ~IMPULSE_GLOBAL_FEAT_CRYPTO_SIGNED);
        }
        std::unique_ptr<impulse_writer_t, decltype(&impulse_writer_destroy)> writer(
            impulse_writer_create_stream(write_cb, user_data, gfeat), &impulse_writer_destroy);
        if (!writer) return IMPULSE_ERR_IO_FAILURE;

        std::vector<std::vector<uint8_t>> owned_buffers;
        impulse_status_t pop_st = populate_writer_from_snapshot(base_snapshot, deltas, delta_count, writer.get(), owned_buffers);
        if (pop_st != IMPULSE_OK) return pop_st;

        return impulse_writer_finalize(writer.get());
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_IO_FAILURE)
}


} // extern "C"
