#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/numpy.h>
#include <pybind11/functional.h>
#include "impulse_graph.h"
#include "impulse_vm.h"
#include "impulse_sidecar.h"
#include "vm/impulse_vm_isa.hpp"
#include "vm/impulse_bytecode_emitter.hpp"
#include "vm/impulse_impscm.hpp"
#include "impulse_cypher.hpp"
#include "impulse_impk.hpp"
#include "impulse_cel.h"
#include "impulse_assert.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>
#include <memory>
#include <stdexcept>
#include <cstdint>
#include <cstring>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace py = pybind11;

// Reference-counted lease over the underlying mmap snapshot handle so exported
// zero-copy memoryviews / NumPy arrays / PyTorch tensors cannot trigger a UAF
// if Snapshot.close() / __exit__() is called while views remain alive (#138).
struct SnapshotLease {
    impulse_snapshot_t* handle = nullptr;
    std::vector<std::shared_ptr<void>> keep_alive;
    explicit SnapshotLease(impulse_snapshot_t* h) : handle(h) {}
    SnapshotLease(impulse_snapshot_t* h, std::vector<std::shared_ptr<void>> leases)
        : handle(h), keep_alive(std::move(leases)) {}
    ~SnapshotLease() {
        if (handle) {
            impulse_snapshot_close(handle);
            handle = nullptr;
        }
        keep_alive.clear();
    }
    SnapshotLease(const SnapshotLease&) = delete;
    SnapshotLease& operator=(const SnapshotLease&) = delete;
};

struct PySnapshotBufferView {
    std::shared_ptr<SnapshotLease> lease;
    const void* ptr = nullptr;
    size_t size = 0;
};

class PyImpulseSnapshot {
public:
    PyImpulseSnapshot(const std::string& path) {
        impulse_status_t status = IMPULSE_OK;
        impulse_snapshot_t* raw = nullptr;
        {
            py::gil_scoped_release release;
            raw = impulse_snapshot_open(path.c_str(), &status);
        }
        if (!raw || status != IMPULSE_OK) {
            throw std::runtime_error("Failed to open snapshot '" + path + "': " + std::string(impulse_get_last_error()));
        }
        IMPULSE_ASSERT(raw != nullptr);
        lease_ = std::make_shared<SnapshotLease>(raw);
        snapshot_ = raw;
    }

    PyImpulseSnapshot(impulse_snapshot_t* raw, std::vector<std::shared_ptr<void>> keep_alive) {
        IMPULSE_ASSERT(raw != nullptr);
        lease_ = std::make_shared<SnapshotLease>(raw, std::move(keep_alive));
        snapshot_ = raw;
    }

    ~PyImpulseSnapshot() {
        close();
    }

    void close() {
        snapshot_ = nullptr;
        lease_.reset();
    }

    const impulse_snapshot_t* raw_handle() const { return snapshot_; }
    std::shared_ptr<SnapshotLease> lease() const { return lease_; }

    bool is_reachable(uint16_t relation_index, uint64_t src_id, uint64_t tgt_id) const {
        auto lease = lease_;
        if (!lease || !lease->handle) return false;
        py::gil_scoped_release release;
        return impulse_snapshot_is_reachable(lease->handle, relation_index, src_id, tgt_id);
    }

    py::dict header() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        impulse_snapshot_header_info_t hdr{};
        impulse_status_t st = impulse_snapshot_get_header(lease->handle, &hdr);
        if (st != IMPULSE_OK) {
            throw std::runtime_error("Failed to read snapshot header: " + std::string(impulse_get_last_error()));
        }
        py::dict res;
        res["magic"] = hdr.magic;
        res["version"] = hdr.version;
        res["data_offset"] = hdr.data_offset;
        res["domain_count"] = hdr.domain_count;
        res["relation_count"] = hdr.relation_count;
        res["index_count"] = hdr.index_count;
        res["timestamp_ms"] = hdr.timestamp_ms;
        res["required_features"] = hdr.required_features;
        res["footer_directory_offset"] = hdr.footer_directory_offset;
        res["footer_directory_bytes"] = hdr.footer_directory_bytes;
        res["file_size"] = hdr.file_size;
        res["header_checksum"] = hdr.header_checksum;
        res["snapshot_uuid"] = py::bytes(reinterpret_cast<const char*>(hdr.snapshot_uuid), 16);
        return res;
    }

    uint64_t file_size() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        return impulse_snapshot_file_size(lease->handle);
    }

    std::string sha256() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        uint8_t digest[32] = {};
        impulse_status_t st = IMPULSE_OK;
        {
            py::gil_scoped_release release;
            st = impulse_snapshot_compute_sha256(lease->handle, digest);
        }
        if (st != IMPULSE_OK) {
            throw std::runtime_error("Failed to compute snapshot SHA-256: " + std::string(impulse_get_last_error()));
        }
        static const char hex[] = "0123456789abcdef";
        std::string out(64, '0');
        for (size_t i = 0; i < 32; ++i) {
            out[i * 2] = hex[(digest[i] >> 4) & 0x0F];
            out[i * 2 + 1] = hex[digest[i] & 0x0F];
        }
        return out;
    }

    uint16_t domain_count() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        return impulse_snapshot_domain_count(lease->handle);
    }

    py::dict get_domain(uint16_t index) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        impulse_domain_catalog_entry_t entry;
        const char* name = nullptr;
        impulse_status_t status = impulse_snapshot_get_domain_entry(lease->handle, index, &entry, &name);
        if (status != IMPULSE_OK) {
            throw std::out_of_range("Invalid domain index: " + std::to_string(index));
        }

        py::dict res;
        res["domain_id"] = entry.domain_id;
        res["key_type"] = entry.key_type;
        res["dense_id_width"] = entry.dense_id_width;
        res["node_count"] = entry.node_count;
        res["attr_count"] = entry.attr_count;
        res["key_attr_index"] = entry.key_attr_index;
        res["name"] = name ? std::string(name) : "";
        return res;
    }

    uint16_t get_domain_attribute_count(uint16_t domain_index) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        if (domain_index >= impulse_snapshot_domain_count(lease->handle)) {
            throw std::out_of_range("Invalid domain index: " + std::to_string(domain_index));
        }
        return impulse_snapshot_get_domain_attribute_count(lease->handle, domain_index);
    }

    static py::dict build_attr_descriptor_dict(const impulse_attribute_descriptor_t& desc, const char* name) {
        py::dict res;
        uint8_t base_type = desc.type_code & 0x7Fu;
        res["name"] = name ? std::string(name) : "";
        res["type_code"] = desc.type_code;
        res["base_type_code"] = base_type;
        res["is_nullable"] = (desc.type_code & 0x80u) != 0;
        res["dimension"] = desc.dimension;
        res["data_offset"] = desc.data_offset;
        res["data_bytes"] = desc.data_bytes;
        res["offsets_offset"] = desc.offsets_offset;
        res["offsets_bytes"] = desc.offsets_bytes;
        if (base_type == 0x15u) {
            res["precision"] = desc.reserved2;
            res["scale"] = desc.reserved1;
        }
        return res;
    }

    py::dict get_domain_attribute_info(uint16_t domain_index, uint16_t attribute_index) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        impulse_attribute_descriptor_t desc{};
        const char* name = nullptr;
        impulse_status_t st = impulse_snapshot_get_domain_attribute_descriptor(
            lease->handle, domain_index, attribute_index, &desc, &name
        );
        if (st != IMPULSE_OK) {
            throw std::out_of_range("Domain attribute info not available for domain " + std::to_string(domain_index) + ", attr " + std::to_string(attribute_index));
        }
        return build_attr_descriptor_dict(desc, name);
    }

    uint16_t relation_count() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        return impulse_snapshot_relation_count(lease->handle);
    }

    py::dict get_relation(uint16_t index) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        impulse_relation_directory_entry_t entry;
        impulse_status_t status = impulse_snapshot_get_relation_entry(lease->handle, index, &entry);
        if (status != IMPULSE_OK) {
            throw std::out_of_range("Invalid relation index: " + std::to_string(index));
        }

        py::dict res;
        res["relation_id"] = entry.relation_id;
        res["src_domain_id"] = entry.src_domain_id;
        res["tgt_domain_id"] = entry.tgt_domain_id;
        res["encoding_id"] = entry.encoding_id;
        res["encoding_type"] = entry.encoding_id;
        res["node_id_width"] = entry.node_id_width;
        res["edge_index_width"] = entry.edge_index_width;
        res["node_count"] = entry.node_count;
        res["edge_count"] = entry.edge_count;
        res["section_features"] = entry.section_features;
        res["attr_count"] = entry.attr_count;
        res["csr_row_off_offset"] = entry.csr_row_off_offset;
        res["csr_row_off_bytes"] = entry.csr_row_off_bytes;
        res["csr_col_idx_offset"] = entry.csr_col_idx_offset;
        res["csr_col_idx_bytes"] = entry.csr_col_idx_bytes;
        res["csc_row_off_offset"] = entry.csc_row_off_offset;
        res["csc_row_off_bytes"] = entry.csc_row_off_bytes;
        res["csc_col_idx_offset"] = entry.csc_col_idx_offset;
        res["csc_col_idx_bytes"] = entry.csc_col_idx_bytes;
        uint16_t snap_ver = impulse_snapshot_version(lease->handle);
        bool is_virt = (snap_ver >= 10) && ((entry.section_features & IMP_REL_FEATURE_VIRTUAL) != 0);
        res["is_virtual"] = is_virt;
        res["has_csr"] = !is_virt && (entry.csr_row_off_bytes > 0 || entry.csr_col_idx_bytes > 0);
        res["has_csc"] = !is_virt && (entry.csc_row_off_bytes > 0 || entry.csc_col_idx_bytes > 0);
        res["has_coo"] = !is_virt && (((snap_ver >= 11) && ((entry.section_features & IMPULSE_SECTION_FEAT_HAS_COO) != 0)) ||
                         (entry.coo_src_bytes > 0 && entry.coo_tgt_bytes > 0));
        res["is_flat_forward"] = !is_virt && entry.encoding_id != 3 &&
                                 entry.csr_row_off_bytes == 0 && entry.csr_col_idx_bytes > 0;
        res["is_flat_reverse"] = !is_virt && entry.encoding_id != 3 &&
                                 entry.csc_row_off_bytes == 0 && entry.csc_col_idx_bytes > 0;
        auto norm_w = [](uint8_t w) -> uint8_t {
            if (w == 16 || w == 2) return 2;
            if (w == 64 || w == 8) return 8;
            return 4;
        };
        uint8_t fallback_w = entry.node_id_width > 0 ? norm_w(entry.node_id_width) : 4;
        uint8_t src_w = fallback_w;
        uint8_t tgt_w = fallback_w;
        uint16_t dcnt = impulse_snapshot_domain_count(lease->handle);
        for (uint16_t di = 0; di < dcnt; ++di) {
            impulse_domain_catalog_entry_t de{};
            if (impulse_snapshot_get_domain_entry(lease->handle, di, &de, nullptr) == IMPULSE_OK) {
                if (de.domain_id == entry.src_domain_id && de.dense_id_width > 0) {
                    src_w = norm_w(de.dense_id_width);
                }
                if (de.domain_id == entry.tgt_domain_id && de.dense_id_width > 0) {
                    tgt_w = norm_w(de.dense_id_width);
                }
            }
        }
        res["src_node_id_width"] = src_w;
        res["tgt_node_id_width"] = tgt_w;
        res["coo_src_offset"] = entry.coo_src_offset;
        res["coo_src_bytes"] = entry.coo_src_bytes;
        res["coo_tgt_offset"] = entry.coo_tgt_offset;
        res["coo_tgt_bytes"] = entry.coo_tgt_bytes;
        res["coo_edge_id_offset"] = entry.coo_edge_id_offset;
        res["coo_edge_id_bytes"] = entry.coo_edge_id_bytes;
        res["coo_order"] = entry.coo_order;
        py::list vcomps;
        if (is_virt) {
            uint16_t vcnt = 0;
            if (impulse_snapshot_get_relation_virtual_components(lease->handle, index, nullptr, 0, &vcnt) == IMPULSE_OK && vcnt > 0) {
                std::vector<uint16_t> ids(vcnt);
                if (impulse_snapshot_get_relation_virtual_components(lease->handle, index, ids.data(), vcnt, &vcnt) == IMPULSE_OK) {
                    for (uint16_t cid : ids) vcomps.append(cid);
                }
            }
        }
        res["virtual_component_ids"] = vcomps;
        const char* rel_name = nullptr;
        if (impulse_snapshot_get_relation_name(lease->handle, index, &rel_name) == IMPULSE_OK && rel_name) {
            res["name"] = std::string(rel_name);
        } else {
            res["name"] = "";
        }
        return res;
    }

    uint16_t index_count() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        return impulse_snapshot_get_index_count(lease->handle);
    }

    uint32_t metadata_count() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        return impulse_snapshot_get_metadata_count(lease->handle);
    }

    py::dict get_index(uint16_t index_idx) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        impulse_index_directory_entry_t entry{};
        const char* name = nullptr;
        impulse_status_t st = impulse_snapshot_get_index_entry(lease->handle, index_idx, &entry, &name);
        if (st != IMPULSE_OK) {
            throw std::out_of_range("Invalid secondary index: " + std::to_string(index_idx));
        }
        py::dict res;
        res["index_id"] = entry.index_id;
        res["domain_id"] = entry.domain_id;
        res["relation_id"] = entry.relation_id;
        res["attribute_index"] = entry.attribute_index;
        res["index_type"] = entry.index_type;
        res["name"] = name ? std::string(name) : "";
        res["data_offset"] = entry.data_offset;
        res["data_bytes"] = entry.data_bytes;
        res["payload_feature_mask"] = entry.payload_feature_mask;
        return res;
    }

    py::dict metadata() const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        py::dict res;
        uint32_t cnt = impulse_snapshot_get_metadata_count(lease->handle);
        for (uint32_t i = 0; i < cnt; ++i) {
            const char* k = nullptr;
            const char* v = nullptr;
            if (impulse_snapshot_get_metadata_entry(lease->handle, i, &k, &v) == IMPULSE_OK && k && v) {
                res[py::str(k)] = py::str(v);
            }
        }
        return res;
    }

    py::object get_metadata(const std::string& key) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        uint32_t lo = 0;
        uint32_t hi = impulse_snapshot_get_metadata_count(lease->handle);
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const char* k = nullptr;
            const char* v = nullptr;
            if (impulse_snapshot_get_metadata_entry(lease->handle, mid, &k, &v) != IMPULSE_OK || !k) {
                break;
            }
            int cmp = key.compare(k);
            if (cmp == 0) {
                return v ? py::object(py::str(v)) : py::object(py::str(""));
            }
            if (cmp > 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return py::none();
    }

    py::memoryview make_pinned_memoryview(const void* ptr, size_t size) const {
        py::object owner = py::cast(PySnapshotBufferView{lease_, ptr, size});
        return py::memoryview(owner);
    }

    py::memoryview get_buffer(uint64_t offset, uint64_t size) const {
        if (!snapshot_ || !lease_) throw std::runtime_error("Snapshot is closed");
        const void* ptr = impulse_snapshot_get_buffer(snapshot_, offset, size);
        if (!ptr) throw std::runtime_error("Invalid buffer offset or size");
        return make_pinned_memoryview(ptr, static_cast<size_t>(size));
    }

    py::memoryview get_csr_row_offsets(uint16_t index) const {
        py::dict rel = get_relation(index);
        uint64_t offset = rel["csr_row_off_offset"].cast<uint64_t>();
        uint64_t bytes = rel["csr_row_off_bytes"].cast<uint64_t>();
        return get_buffer(offset, bytes);
    }

    py::memoryview get_csr_col_indices(uint16_t index) const {
        py::dict rel = get_relation(index);
        uint64_t offset = rel["csr_col_idx_offset"].cast<uint64_t>();
        uint64_t bytes = rel["csr_col_idx_bytes"].cast<uint64_t>();
        return get_buffer(offset, bytes);
    }

    py::memoryview get_csc_row_offsets(uint16_t index) const {
        if (!snapshot_ || !lease_) throw std::runtime_error("Snapshot is closed");
        const uint32_t* csc_offsets = nullptr;
        const uint32_t* csc_targets = nullptr;
        uint64_t row_count = 0, edge_count = 0;
        impulse_status_t st = impulse_snapshot_get_relation_csc_buffers(
            snapshot_, index, &csc_offsets, &csc_targets, &row_count, &edge_count
        );
        if (st != IMPULSE_OK || !csc_offsets) {
            throw std::runtime_error("CSC buffers not available for relation " + std::to_string(index));
        }
        return make_pinned_memoryview(csc_offsets, static_cast<size_t>((row_count + 1) * sizeof(uint32_t)));
    }

    py::memoryview get_csc_col_indices(uint16_t index) const {
        if (!snapshot_ || !lease_) throw std::runtime_error("Snapshot is closed");
        const uint32_t* csc_offsets = nullptr;
        const uint32_t* csc_targets = nullptr;
        uint64_t row_count = 0, edge_count = 0;
        impulse_status_t st = impulse_snapshot_get_relation_csc_buffers(
            snapshot_, index, &csc_offsets, &csc_targets, &row_count, &edge_count
        );
        if (st != IMPULSE_OK || !csc_targets) {
            throw std::runtime_error("CSC buffers not available for relation " + std::to_string(index));
        }
        return make_pinned_memoryview(csc_targets, static_cast<size_t>(edge_count * sizeof(uint32_t)));
    }

    py::memoryview get_attribute_data(uint16_t relation_index, uint16_t attribute_index) const {
        if (!snapshot_ || !lease_) throw std::runtime_error("Snapshot is closed");
        const void* data = nullptr;
        uint64_t data_bytes = 0;
        const void* offsets = nullptr;
        uint64_t offsets_bytes = 0;
        uint8_t type_code = 0;
        uint32_t dimension = 0;
        impulse_status_t st = impulse_snapshot_get_attribute_buffers(
            snapshot_, relation_index, attribute_index,
            &data, &data_bytes, &offsets, &offsets_bytes, &type_code, &dimension
        );
        if (st != IMPULSE_OK || !data) {
            throw std::runtime_error("Attribute buffer not available for relation " + std::to_string(relation_index) + ", attr " + std::to_string(attribute_index));
        }
        return make_pinned_memoryview(data, static_cast<size_t>(data_bytes));
    }

    py::object get_attribute_offsets(uint16_t relation_index, uint16_t attribute_index) const {
        if (!snapshot_ || !lease_) throw std::runtime_error("Snapshot is closed");
        const void* data = nullptr;
        uint64_t data_bytes = 0;
        const void* offsets = nullptr;
        uint64_t offsets_bytes = 0;
        uint8_t type_code = 0;
        uint32_t dimension = 0;
        impulse_status_t st = impulse_snapshot_get_attribute_buffers(
            snapshot_, relation_index, attribute_index,
            &data, &data_bytes, &offsets, &offsets_bytes, &type_code, &dimension
        );
        if (st != IMPULSE_OK || !offsets || offsets_bytes == 0) {
            return py::none();
        }
        return make_pinned_memoryview(offsets, static_cast<size_t>(offsets_bytes));
    }

    py::dict get_attribute_info(uint16_t relation_index, uint16_t attribute_index) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        impulse_attribute_descriptor_t desc{};
        const char* name = nullptr;
        impulse_status_t st = impulse_snapshot_get_attribute_descriptor(
            lease->handle, relation_index, attribute_index, &desc, &name
        );
        if (st != IMPULSE_OK) {
            throw std::out_of_range("Attribute info not available for relation " + std::to_string(relation_index) + ", attr " + std::to_string(attribute_index));
        }
        return build_attr_descriptor_dict(desc, name);
    }

    py::tuple sample_neighbors(uint16_t relation_index, const std::vector<uint64_t>& nodes, int k_samples, uint64_t seed) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        size_t out_count = 0;
        impulse_status_t status = IMPULSE_OK;
        {
            py::gil_scoped_release release;
            status = impulse_snapshot_sample_neighbors(
                lease->handle, relation_index, nodes.data(), nodes.size(), k_samples, seed, nullptr, nullptr, 0, &out_count
            );
        }
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to dry-run sample_neighbors: " + std::string(impulse_get_last_error()));
        }

        py::array_t<uint64_t> src_arr(out_count);
        py::array_t<uint64_t> tgt_arr(out_count);

        if (out_count > 0) {
            uint64_t* src_ptr = src_arr.mutable_data();
            uint64_t* tgt_ptr = tgt_arr.mutable_data();
            {
                py::gil_scoped_release release;
                status = impulse_snapshot_sample_neighbors(
                    lease->handle, relation_index, nodes.data(), nodes.size(), k_samples, seed,
                    src_ptr, tgt_ptr, out_count, &out_count
                );
            }
            if (status != IMPULSE_OK) {
                throw std::runtime_error("Failed to execute sample_neighbors: " + std::string(impulse_get_last_error()));
            }
        }
        return py::make_tuple(src_arr, tgt_arr);
    }


    uint32_t resolve_dense_id(uint16_t domain_id, const std::string& key) const {
        auto lease = lease_;
        if (!lease || !lease->handle) throw std::runtime_error("Snapshot is closed");
        uint32_t node_id = 0;
        impulse_status_t status = IMPULSE_OK;
        {
            py::gil_scoped_release release;
            status = impulse_snapshot_resolve_key(lease->handle, domain_id, key.data(), key.size(), &node_id);
        }
        if (status == IMPULSE_ERR_INVALID_ARGUMENT) {
            throw py::key_error("Key '" + key + "' not found in domain " + std::to_string(domain_id));
        } else if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to resolve key: " + std::string(impulse_get_last_error()));
        }
        return node_id;
    }

    py::bytes resolve_key(uint16_t domain_id, uint32_t node_id) const {
        if (!snapshot_) throw std::runtime_error("Snapshot is closed");
        const void* key_bytes = nullptr;
        size_t key_len = 0;
        impulse_status_t status = impulse_snapshot_resolve_dense_id(snapshot_, domain_id, node_id, &key_bytes, &key_len);
        if (status == IMPULSE_ERR_INVALID_ARGUMENT) {
            throw py::index_error("Node ID " + std::to_string(node_id) + " not found in domain " + std::to_string(domain_id));
        } else if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to resolve dense ID: " + std::string(impulse_get_last_error()));
        }
        return py::bytes(static_cast<const char*>(key_bytes), key_len);
    }

private:
    std::shared_ptr<SnapshotLease> lease_;
    impulse_snapshot_t* snapshot_ = nullptr;
};

class PyImpulseWriter {
public:
    PyImpulseWriter(const std::string& output_path, uint64_t global_features = IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED) {
        writer_ = impulse_writer_create(output_path.c_str(), global_features);
        if (!writer_) {
            throw std::runtime_error("Failed to create snapshot writer: " + std::string(impulse_get_last_error()));
        }
        IMPULSE_ASSERT(writer_ != nullptr);
    }

    ~PyImpulseWriter() {
        destroy();
    }

    void destroy() {
        if (writer_) {
            impulse_writer_destroy(writer_);
            writer_ = nullptr;
        }
    }

    void add_domain(uint16_t domain_id, uint8_t key_type, const std::string& name) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_add_domain(writer_, domain_id, key_type, name.c_str());
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add domain: " + std::string(impulse_get_last_error()));
        }
    }

    void set_domain_node_count(uint16_t domain_index, uint64_t node_count) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_set_domain_node_count(writer_, domain_index, node_count);
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to set domain node count: " + std::string(impulse_get_last_error()));
        }
    }

    void add_domain_attribute_decimal64(
        uint16_t domain_index,
        const std::string& name,
        uint8_t type_code,
        uint32_t dimension,
        uint16_t precision,
        uint8_t scale,
        py::object data
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        py::buffer_info data_info = py::buffer(data).request();
        const void* data_ptr = data_info.ptr;
        uint64_t data_bytes = static_cast<uint64_t>(data_info.size * data_info.itemsize);

        impulse_status_t status = impulse_writer_add_domain_attribute_decimal64(
            writer_, domain_index, name.c_str(), type_code, dimension,
            precision, scale, data_ptr, data_bytes
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add domain decimal64 attribute: " + std::string(impulse_get_last_error()));
        }
    }

    void set_domain_key_attr(uint16_t domain_index, uint16_t key_attr_index) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_set_domain_key_attr(writer_, domain_index, key_attr_index);
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to set domain key attr: " + std::string(impulse_get_last_error()));
        }
    }

    void add_domain_attribute(
        uint16_t domain_index,
        const std::string& name,
        uint8_t type_code,
        uint32_t dimension,
        py::object data,
        py::object offsets = py::none()
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        py::buffer_info data_info = py::buffer(data).request();
        const void* data_ptr = data_info.ptr;
        uint64_t data_bytes = static_cast<uint64_t>(data_info.size * data_info.itemsize);

        const void* offsets_ptr = nullptr;
        uint64_t offsets_bytes = 0;
        py::buffer_info offsets_info;
        if (!offsets.is_none()) {
            offsets_info = py::buffer(offsets).request();
            offsets_ptr = offsets_info.ptr;
            offsets_bytes = static_cast<uint64_t>(offsets_info.size * offsets_info.itemsize);
        }

        impulse_status_t status = impulse_writer_add_domain_attribute(
            writer_, domain_index, name.c_str(), type_code, dimension,
            data_ptr, data_bytes, offsets_ptr, offsets_bytes
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add domain attribute: " + std::string(impulse_get_last_error()));
        }
    }

    void add_relation(
        uint16_t src_domain_id,
        uint16_t tgt_domain_id,
        uint8_t encoding_type,
        uint64_t node_count,
        uint64_t edge_count,
        uint64_t section_features,
        const std::vector<uint32_t>& row_offsets,
        const std::vector<uint32_t>& col_indices
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_add_relation(
            writer_, src_domain_id, tgt_domain_id, encoding_type,
            node_count, edge_count, section_features,
            row_offsets.data(), row_offsets.size() * sizeof(uint32_t),
            col_indices.data(), col_indices.size() * sizeof(uint32_t)
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add relation: " + std::string(impulse_get_last_error()));
        }
    }

    uint16_t add_relation_ex(
        uint16_t src_domain_id,
        uint16_t tgt_domain_id,
        uint8_t encoding_type,
        uint64_t node_count,
        uint64_t edge_count,
        uint64_t section_features,
        const std::vector<uint32_t>& csr_row_offsets,
        const std::vector<uint32_t>& csr_col_indices,
        py::object csc_row_offsets = py::none(),
        py::object csc_col_indices = py::none(),
        const std::string& name = ""
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        std::vector<uint32_t> csc_ro;
        std::vector<uint32_t> csc_ci;
        const void* csc_ro_ptr = nullptr;
        uint64_t csc_ro_bytes = 0;
        const void* csc_ci_ptr = nullptr;
        uint64_t csc_ci_bytes = 0;
        if (!csc_row_offsets.is_none() && !csc_col_indices.is_none()) {
            csc_ro = csc_row_offsets.cast<std::vector<uint32_t>>();
            csc_ci = csc_col_indices.cast<std::vector<uint32_t>>();
            csc_ro_ptr = csc_ro.data();
            csc_ro_bytes = csc_ro.size() * sizeof(uint32_t);
            csc_ci_ptr = csc_ci.data();
            csc_ci_bytes = csc_ci.size() * sizeof(uint32_t);
        }
        impulse_status_t status = impulse_writer_add_relation_ex(
            writer_, src_domain_id, tgt_domain_id, encoding_type,
            4 /*node_id_width*/, 4 /*edge_index_width*/,
            node_count, edge_count, section_features,
            csr_row_offsets.data(), csr_row_offsets.size() * sizeof(uint32_t),
            csr_col_indices.data(), csr_col_indices.size() * sizeof(uint32_t),
            csc_ro_ptr, csc_ro_bytes,
            csc_ci_ptr, csc_ci_bytes,
            nullptr, 0, nullptr, 0, nullptr, 0, 0
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add relation_ex: " + std::string(impulse_get_last_error()));
        }
        uint16_t rel_idx = relation_count_++;
        if (!name.empty()) {
            status = impulse_writer_set_relation_name(writer_, rel_idx, name.c_str());
            if (status != IMPULSE_OK) {
                throw std::runtime_error("Failed to set relation name: " + std::string(impulse_get_last_error()));
            }
        }
        return rel_idx;
    }

    void set_relation_name(uint16_t relation_index, const std::string& name) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_set_relation_name(writer_, relation_index, name.c_str());
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to set relation name: " + std::string(impulse_get_last_error()));
        }
    }

    void add_attribute(
        uint16_t relation_index,
        const std::string& name,
        uint8_t type_code,
        uint32_t dimension,
        py::object data,
        py::object offsets = py::none()
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        py::buffer_info data_info = py::buffer(data).request();
        const void* data_ptr = data_info.ptr;
        uint64_t data_bytes = static_cast<uint64_t>(data_info.size * data_info.itemsize);

        const void* offsets_ptr = nullptr;
        uint64_t offsets_bytes = 0;
        py::buffer_info offsets_info;
        if (!offsets.is_none()) {
            offsets_info = py::buffer(offsets).request();
            offsets_ptr = offsets_info.ptr;
            offsets_bytes = static_cast<uint64_t>(offsets_info.size * offsets_info.itemsize);
        }

        impulse_status_t status = impulse_writer_add_attribute(
            writer_, relation_index, name.c_str(), type_code, dimension,
            data_ptr, data_bytes, offsets_ptr, offsets_bytes
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add attribute: " + std::string(impulse_get_last_error()));
        }
    }

    void add_attribute_decimal64(
        uint16_t relation_index,
        const std::string& name,
        uint8_t type_code,
        uint32_t dimension,
        uint16_t precision,
        uint8_t scale,
        py::object data
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        py::buffer_info data_info = py::buffer(data).request();
        const void* data_ptr = data_info.ptr;
        uint64_t data_bytes = static_cast<uint64_t>(data_info.size * data_info.itemsize);

        impulse_status_t status = impulse_writer_add_attribute_decimal64(
            writer_, relation_index, name.c_str(), type_code, dimension,
            precision, scale, data_ptr, data_bytes
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add decimal64 attribute: " + std::string(impulse_get_last_error()));
        }
    }

    void set_metadata(const std::string& key, const std::string& value) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_set_metadata(writer_, key.c_str(), value.c_str());
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to set metadata: " + std::string(impulse_get_last_error()));
        }
    }

    void add_index(
        uint16_t domain_id,
        uint16_t relation_id,
        uint16_t attribute_index,
        uint8_t index_type,
        const std::string& index_name,
        const py::bytes& index_data,
        uint64_t payload_feature_mask = 0
    ) {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        std::string_view sv(index_data);
        impulse_status_t status = impulse_writer_add_index(
            writer_, domain_id, relation_id, attribute_index, index_type,
            index_name.c_str(), sv.data(), static_cast<uint64_t>(sv.size()), payload_feature_mask
        );
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to add index: " + std::string(impulse_get_last_error()));
        }
    }

    void finalize() {
        if (!writer_) throw std::runtime_error("Writer is destroyed");
        impulse_status_t status = impulse_writer_finalize(writer_);
        if (status != IMPULSE_OK) {
            throw std::runtime_error("Failed to finalize snapshot: " + std::string(impulse_get_last_error()));
        }
    }

private:
    impulse_writer_t* writer_ = nullptr;
    uint16_t relation_count_ = 0;
};

static impulse_sidecar_dtype_t parse_sidecar_dtype(const std::string& s) {
    if (s == "auto" || s.empty()) return IMPULSE_SIDECAR_DTYPE_AUTO;
    if (s == "f32" || s == "float32" || s == "<f4") return IMPULSE_SIDECAR_F32;
    if (s == "f64" || s == "float64" || s == "<f8") return IMPULSE_SIDECAR_F64;
    if (s == "i64" || s == "int64" || s == "<i8") return IMPULSE_SIDECAR_I64;
    if (s == "u64" || s == "uint64" || s == "<u8") return IMPULSE_SIDECAR_U64;
    if (s == "bitset" || s == "frontier_bitset") return IMPULSE_SIDECAR_FRONTIER_BITSET;
    if (s == "u32" || s == "frontier_u32" || s == "<u4") return IMPULSE_SIDECAR_FRONTIER_U32;
    if (s == "frontier_u64") return IMPULSE_SIDECAR_FRONTIER_U64;
    throw std::invalid_argument("Unsupported sidecar dtype: " + s);
}

static std::string sidecar_dtype_name(impulse_sidecar_dtype_t dt) {
    switch (dt) {
        case IMPULSE_SIDECAR_F32:             return "f32";
        case IMPULSE_SIDECAR_F64:             return "f64";
        case IMPULSE_SIDECAR_I64:             return "i64";
        case IMPULSE_SIDECAR_U64:             return "u64";
        case IMPULSE_SIDECAR_FRONTIER_BITSET: return "frontier_bitset";
        case IMPULSE_SIDECAR_FRONTIER_U32:    return "frontier_u32";
        case IMPULSE_SIDECAR_FRONTIER_U64:    return "frontier_u64";
        default:                              return "auto";
    }
}

class PySidecar {
public:
    PySidecar(impulse_sidecar_t* handle) : handle_(handle) {}
    ~PySidecar() { close(); }

    PySidecar(const PySidecar&) = delete;
    PySidecar& operator=(const PySidecar&) = delete;

    static std::shared_ptr<PySidecar> open_raw(
        const std::string& path,
        const std::string& dtype_str,
        const PyImpulseSnapshot* snapshot = nullptr,
        uint16_t domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND,
        const std::string& io_mode = "mmap",
        const std::string& nan_policy = "as_null",
        const std::optional<std::string>& valid_bits_path = std::nullopt,
        bool relation_bound = false,
        bool strict_align_64 = false
    ) {
        impulse_sidecar_dtype_t dt = parse_sidecar_dtype(dtype_str);
        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        if (io_mode == "mmap") opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        else if (io_mode == "read") opts.io_mode = IMPULSE_SIDECAR_IO_READ;
        else throw std::invalid_argument("io_mode must be 'mmap' or 'read'");

        if (nan_policy == "as_null") opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
        else if (nan_policy == "reject") opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        else throw std::invalid_argument("nan_policy must be 'as_null' or 'reject'");

        if (relation_bound) opts.flags |= IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
        if (strict_align_64) opts.flags |= IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
        opts.domain_id = domain_id;
        opts.valid_bits_path = valid_bits_path.has_value() ? valid_bits_path->c_str() : nullptr;

        auto lease = snapshot ? snapshot->lease() : nullptr;
        const impulse_snapshot_t* s_ptr = lease ? lease->handle : nullptr;

        impulse_sidecar_t* sc = nullptr;
        impulse_vm_status_t st;
        {
            py::gil_scoped_release release;
            st = impulse_sidecar_open_raw(path.c_str(), dt, s_ptr, &opts, &sc);
        }
        if (st != IMPULSE_VM_OK || !sc) {
            throw std::runtime_error(std::string("impulse_sidecar_open_raw failed: ") + impulse_vm_status_string(st));
        }
        return std::make_shared<PySidecar>(sc);
    }

    static std::shared_ptr<PySidecar> open_raw_range(
        const std::string& path,
        uint64_t byte_offset,
        uint64_t byte_len,
        const std::string& dtype_str,
        const PyImpulseSnapshot* snapshot = nullptr,
        uint16_t domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND,
        const std::string& io_mode = "mmap",
        const std::string& nan_policy = "as_null",
        const std::optional<std::string>& valid_bits_path = std::nullopt,
        bool relation_bound = false,
        bool strict_align_64 = false
    ) {
        impulse_sidecar_dtype_t dt = parse_sidecar_dtype(dtype_str);
        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        if (io_mode == "mmap") opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        else if (io_mode == "read") opts.io_mode = IMPULSE_SIDECAR_IO_READ;
        else throw std::invalid_argument("io_mode must be 'mmap' or 'read'");

        if (nan_policy == "as_null") opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
        else if (nan_policy == "reject") opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        else throw std::invalid_argument("nan_policy must be 'as_null' or 'reject'");

        if (relation_bound) opts.flags |= IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
        if (strict_align_64) opts.flags |= IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
        opts.domain_id = domain_id;
        opts.valid_bits_path = valid_bits_path.has_value() ? valid_bits_path->c_str() : nullptr;

        auto lease = snapshot ? snapshot->lease() : nullptr;
        const impulse_snapshot_t* s_ptr = lease ? lease->handle : nullptr;

        impulse_sidecar_t* sc = nullptr;
        impulse_vm_status_t st;
        {
            py::gil_scoped_release release;
            st = impulse_sidecar_open_raw_range(path.c_str(), byte_offset, byte_len, dt, s_ptr, &opts, &sc);
        }
        if (st != IMPULSE_VM_OK || !sc) {
            throw std::runtime_error(std::string("impulse_sidecar_open_raw_range failed: ") + impulse_vm_status_string(st));
        }
        return std::make_shared<PySidecar>(sc);
    }

    static std::shared_ptr<PySidecar> open_npy(
        const std::string& path,
        const PyImpulseSnapshot* snapshot = nullptr,
        uint16_t domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND,
        const std::string& io_mode = "mmap",
        const std::string& nan_policy = "as_null",
        const std::optional<std::string>& valid_bits_path = std::nullopt,
        bool relation_bound = false,
        bool strict_align_64 = false
    ) {
        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        if (io_mode == "mmap") opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        else if (io_mode == "read") opts.io_mode = IMPULSE_SIDECAR_IO_READ;
        else throw std::invalid_argument("io_mode must be 'mmap' or 'read'");

        if (nan_policy == "as_null") opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
        else if (nan_policy == "reject") opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        else throw std::invalid_argument("nan_policy must be 'as_null' or 'reject'");

        if (relation_bound) opts.flags |= IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
        if (strict_align_64) opts.flags |= IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
        opts.domain_id = domain_id;
        opts.valid_bits_path = valid_bits_path.has_value() ? valid_bits_path->c_str() : nullptr;

        auto lease = snapshot ? snapshot->lease() : nullptr;
        const impulse_snapshot_t* s_ptr = lease ? lease->handle : nullptr;

        impulse_sidecar_t* sc = nullptr;
        impulse_vm_status_t st;
        {
            py::gil_scoped_release release;
            st = impulse_sidecar_open_npy(path.c_str(), s_ptr, &opts, &sc);
        }
        if (st != IMPULSE_VM_OK || !sc) {
            throw std::runtime_error(std::string("impulse_sidecar_open_npy failed: ") + impulse_vm_status_string(st));
        }
        return std::make_shared<PySidecar>(sc);
    }

    void close() {
        if (handle_) {
            impulse_sidecar_close(handle_);
            handle_ = nullptr;
        }
    }

    std::string dtype() const {
        if (!handle_) throw std::runtime_error("Sidecar is closed");
        return sidecar_dtype_name(impulse_sidecar_dtype(handle_));
    }

    uint64_t count() const {
        if (!handle_) throw std::runtime_error("Sidecar is closed");
        return impulse_sidecar_count(handle_);
    }

    const impulse_sidecar_t* handle() const {
        if (!handle_) throw std::runtime_error("Sidecar is closed");
        return handle_;
    }

private:
    impulse_sidecar_t* handle_ = nullptr;
};

static impulse_slice_view_t py_buf_to_slice_view(const py::buffer_info& info) {
    if (info.ndim != 1) throw std::invalid_argument("overlay buffer must be 1-D");
    if (info.size > 1 && info.strides[0] != info.itemsize) {
        throw std::invalid_argument("overlay buffer must be C-contiguous");
    }
    impulse_slice_view_t sv{};
    sv.struct_size = sizeof(sv);
    sv.count = static_cast<uint64_t>(info.size);
    sv.data_ptr = info.ptr;
    sv.valid_bits_ptr = nullptr;
    const std::string& f = info.format;
    if (f == py::format_descriptor<float>::format()) sv.dtype = IMPULSE_SIDECAR_F32;
    else if (f == py::format_descriptor<double>::format()) sv.dtype = IMPULSE_SIDECAR_F64;
    else if (f == py::format_descriptor<int8_t>::format() || f == "b") sv.dtype = IMPULSE_SIDECAR_I8;
    else if (f == py::format_descriptor<uint8_t>::format() || f == "B") sv.dtype = IMPULSE_SIDECAR_U8;
    else if (f == py::format_descriptor<int16_t>::format() || f == "h") sv.dtype = IMPULSE_SIDECAR_I16;
    else if (f == py::format_descriptor<uint16_t>::format() || f == "H") sv.dtype = IMPULSE_SIDECAR_U16;
    else if (f == py::format_descriptor<int32_t>::format() || f == "i" || (f == "l" && info.itemsize == 4)) sv.dtype = IMPULSE_SIDECAR_I32;
    else if (f == py::format_descriptor<uint32_t>::format() || f == "I" || (f == "L" && info.itemsize == 4)) sv.dtype = IMPULSE_SIDECAR_U32;
    else if (f == py::format_descriptor<int64_t>::format() || f == "q" || (f == "l" && info.itemsize == 8)) sv.dtype = IMPULSE_SIDECAR_I64;
    else if (f == py::format_descriptor<uint64_t>::format() || f == "Q" || (f == "L" && info.itemsize == 8)) sv.dtype = IMPULSE_SIDECAR_U64;
    else throw std::invalid_argument("Unsupported overlay buffer dtype format: " + f);
    return sv;
}

static std::shared_ptr<py::buffer_info> make_gil_safe_buffer_info(py::buffer& buf) {
    auto* raw = new py::buffer_info(buf.request(false));
    return std::shared_ptr<py::buffer_info>(raw, [](py::buffer_info* p) noexcept {
        if (!p) return;
        if (Py_IsInitialized()) {
            py::gil_scoped_acquire gil;
            delete p;
        } else {
            delete p;
        }
    });
}

static uint32_t parse_overlay_flags(const std::string& nan_policy, bool strict_align_64) {
    uint32_t flags = 0u;
    if (nan_policy == "as_null") flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
    else if (nan_policy == "reject") flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
    else throw std::invalid_argument("nan_policy must be 'as_null' or 'reject'");
    if (strict_align_64) flags |= IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
    return flags;
}

class PyCompositeBuilder {
public:
    explicit PyCompositeBuilder(const PyImpulseSnapshot& base) {
        auto base_lease = base.lease();
        if (!base_lease || !base_lease->handle) {
            throw std::runtime_error("Base snapshot is closed");
        }
        impulse_vm_status_t st = impulse_composite_builder_create(base_lease->handle, &builder_);
        if (st != IMPULSE_VM_OK || !builder_) {
            throw std::runtime_error(std::string("impulse_composite_builder_create failed: ") + impulse_vm_status_string(st));
        }
        keep_alive_.push_back(std::move(base_lease));
    }

    ~PyCompositeBuilder() {
        if (builder_) {
            impulse_composite_builder_destroy(builder_);
            builder_ = nullptr;
        }
    }

    PyCompositeBuilder(const PyCompositeBuilder&) = delete;
    PyCompositeBuilder& operator=(const PyCompositeBuilder&) = delete;

    void attach_domain_attr(
        uint16_t domain_id,
        const std::string& attr_name,
        py::object src,
        const std::string& nan_policy = "as_null",
        bool strict_align_64 = false
    ) {
        if (!builder_) throw std::runtime_error("CompositeBuilder already built");
        if (py::isinstance<PySidecar>(src)) {
            auto sc = src.cast<std::shared_ptr<PySidecar>>();
            impulse_vm_status_t st = impulse_composite_attach_domain_sidecar(builder_, domain_id, attr_name.c_str(), sc->handle());
            if (st != IMPULSE_VM_OK) {
                throw std::runtime_error(std::string("attach_domain_sidecar failed: ") + impulse_vm_status_string(st));
            }
            keep_alive_.push_back(std::move(sc));
            return;
        }
        auto buf = src.cast<py::buffer>();
        auto info = make_gil_safe_buffer_info(buf);
        impulse_slice_view_t sv = py_buf_to_slice_view(*info);
        uint32_t flags = parse_overlay_flags(nan_policy, strict_align_64);
        impulse_vm_status_t st = impulse_composite_attach_domain_attr(builder_, domain_id, attr_name.c_str(), &sv, flags);
        if (st != IMPULSE_VM_OK) {
            throw std::runtime_error(std::string("attach_domain_attr failed: ") + impulse_vm_status_string(st));
        }
        keep_alive_.push_back(std::move(info));
    }

    void attach_edge_attr(
        uint16_t relation_id,
        const std::string& attr_name,
        py::object src,
        const std::string& nan_policy = "as_null",
        bool strict_align_64 = false
    ) {
        if (!builder_) throw std::runtime_error("CompositeBuilder already built");
        if (py::isinstance<PySidecar>(src)) {
            auto sc = src.cast<std::shared_ptr<PySidecar>>();
            impulse_vm_status_t st = impulse_composite_attach_edge_sidecar(builder_, relation_id, attr_name.c_str(), sc->handle());
            if (st != IMPULSE_VM_OK) {
                throw std::runtime_error(std::string("attach_edge_sidecar failed: ") + impulse_vm_status_string(st));
            }
            keep_alive_.push_back(std::move(sc));
            return;
        }
        auto buf = src.cast<py::buffer>();
        auto info = make_gil_safe_buffer_info(buf);
        impulse_slice_view_t sv = py_buf_to_slice_view(*info);
        uint32_t flags = parse_overlay_flags(nan_policy, strict_align_64);
        impulse_vm_status_t st = impulse_composite_attach_edge_attr(builder_, relation_id, attr_name.c_str(), &sv, flags);
        if (st != IMPULSE_VM_OK) {
            throw std::runtime_error(std::string("attach_edge_attr failed: ") + impulse_vm_status_string(st));
        }
        keep_alive_.push_back(std::move(info));
    }

    uint16_t attach_relation_csr(
        const std::string& relation_name,
        uint16_t src_domain_id,
        uint16_t tgt_domain_id,
        py::buffer csr_off_buf,
        py::buffer csr_col_buf,
        std::optional<py::buffer> csc_off_buf = std::nullopt,
        std::optional<py::buffer> csc_col_buf = std::nullopt,
        std::optional<py::buffer> csc_eid_buf = std::nullopt
    ) {
        if (!builder_) throw std::runtime_error("CompositeBuilder already built");
        auto i_off = make_gil_safe_buffer_info(csr_off_buf);
        auto i_col = make_gil_safe_buffer_info(csr_col_buf);
        impulse_slice_view_t sv_off = py_buf_to_slice_view(*i_off);
        impulse_slice_view_t sv_col = py_buf_to_slice_view(*i_col);

        std::shared_ptr<py::buffer_info> i_coff, i_ccol, i_ceid;
        impulse_slice_view_t sv_coff{}, sv_ccol{}, sv_ceid{};
        if (csc_off_buf.has_value()) {
            i_coff = make_gil_safe_buffer_info(*csc_off_buf);
            sv_coff = py_buf_to_slice_view(*i_coff);
        }
        if (csc_col_buf.has_value()) {
            i_ccol = make_gil_safe_buffer_info(*csc_col_buf);
            sv_ccol = py_buf_to_slice_view(*i_ccol);
        }
        if (csc_eid_buf.has_value()) {
            i_ceid = make_gil_safe_buffer_info(*csc_eid_buf);
            sv_ceid = py_buf_to_slice_view(*i_ceid);
        }

        uint16_t out_rel_id = 0u;
        impulse_vm_status_t st = impulse_composite_attach_relation_csr(
            builder_, relation_name.c_str(), src_domain_id, tgt_domain_id,
            &sv_off, &sv_col,
            i_coff ? &sv_coff : nullptr,
            i_ccol ? &sv_ccol : nullptr,
            i_ceid ? &sv_ceid : nullptr,
            &out_rel_id);
        if (st != IMPULSE_VM_OK) {
            throw std::runtime_error(std::string("attach_relation_csr failed: ") + impulse_vm_status_string(st));
        }
        keep_alive_.push_back(std::move(i_off));
        keep_alive_.push_back(std::move(i_col));
        if (i_coff) keep_alive_.push_back(std::move(i_coff));
        if (i_ccol) keep_alive_.push_back(std::move(i_ccol));
        if (i_ceid) keep_alive_.push_back(std::move(i_ceid));
        return out_rel_id;
    }

    std::unique_ptr<PyImpulseSnapshot> build() {
        if (!builder_) throw std::runtime_error("CompositeBuilder already built");
        impulse_snapshot_t* comp = nullptr;
        impulse_vm_status_t st = impulse_composite_build(builder_, &comp);
        impulse_composite_builder_destroy(builder_);
        builder_ = nullptr;
        if (st != IMPULSE_VM_OK || !comp) {
            throw std::runtime_error(std::string("impulse_composite_build failed: ") + impulse_vm_status_string(st));
        }
        return std::make_unique<PyImpulseSnapshot>(comp, std::move(keep_alive_));
    }

private:
    impulse_composite_builder_t* builder_ = nullptr;
    std::vector<std::shared_ptr<void>> keep_alive_;
};

class PyVmWorkspace {
public:
    explicit PyVmWorkspace(size_t scratch_bytes = 4 * 1024 * 1024) {
        size_t aligned = ((scratch_bytes + 127) / 128) * 128;
        if (aligned < 65536) aligned = 65536;
#if defined(_MSC_VER)
        buf_ = _aligned_malloc(aligned, 128);
#else
        if (posix_memalign(&buf_, 128, aligned) != 0) buf_ = nullptr;
#endif
        if (!buf_) throw std::bad_alloc();
        std::memset(buf_, 0, aligned);
        cap_ = aligned;
        impulse_vm_status_t rc = impulse_workspace_init(buf_, cap_, &ws_);
        if (rc != IMPULSE_VM_OK || !ws_) {
            destroy();
            throw std::runtime_error("impulse_workspace_init failed: status=" + std::to_string(rc));
        }
    }

    ~PyVmWorkspace() { destroy(); }

    void destroy() {
        ws_ = nullptr;
        if (buf_) {
#if defined(_MSC_VER)
            _aligned_free(buf_);
#else
            std::free(buf_);
#endif
            buf_ = nullptr;
            cap_ = 0;
        }
    }

    uint32_t execute(
        const py::bytes& impb_bytes,
        const PyImpulseSnapshot* snapshot,
        const std::vector<uint64_t>& seed_ids = {},
        uint16_t domain_id = 0,
        uint64_t gas_limit = UINT64_MAX
    ) {
        if (!ws_) throw std::runtime_error("VmWorkspace has been destroyed");
        auto lease = snapshot ? snapshot->lease() : nullptr;
        const impulse_snapshot_t* s_ptr = lease ? lease->handle : nullptr;
        std::string prog = impb_bytes;

        impulse_vm_param_binding_t binding{};
        impulse_vm_params_t params{};
        params.gas_limit = gas_limit;
        if (!seed_ids.empty()) {
            binding.param_id = 0;
            binding.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
            binding.domain_id = domain_id;
            binding.count = static_cast<uint32_t>(seed_ids.size());
            binding.data_ptr = seed_ids.data();
            params.bindings = &binding;
            params.binding_count = 1;
        }

        size_t out_bytes = 0;
        impulse_vm_status_t rc;
        {
            py::gil_scoped_release release;
            rc = impulse_vm_execute(
                prog.data(), prog.size(), s_ptr, &params, ws_, nullptr, 0, &out_bytes);
        }
        return rc;
    }

    uint32_t execute_params(
        const py::bytes& impb_bytes,
        const PyImpulseSnapshot* snapshot,
        const py::list& bindings_list,
        uint64_t gas_limit = UINT64_MAX
    ) {
        if (!ws_) throw std::runtime_error("VmWorkspace has been destroyed");
        auto lease = snapshot ? snapshot->lease() : nullptr;
        const impulse_snapshot_t* s_ptr = lease ? lease->handle : nullptr;
        std::string prog = impb_bytes;

        std::vector<impulse_vm_param_binding_t> bindings;
        std::vector<std::vector<uint64_t>> owned_u64_bufs;
        std::vector<std::vector<int64_t>> owned_i64_bufs;
        std::vector<std::vector<double>> owned_f64_bufs;
        std::vector<std::string> owned_str_bufs;
        std::vector<py::buffer_info> pinned_buffers;
        bindings.reserve(bindings_list.size());
        owned_u64_bufs.reserve(bindings_list.size());
        owned_i64_bufs.reserve(bindings_list.size());
        owned_f64_bufs.reserve(bindings_list.size());
        owned_str_bufs.reserve(bindings_list.size());
        pinned_buffers.reserve(bindings_list.size());

        for (const auto& item : bindings_list) {
            py::dict d = item.cast<py::dict>();
            uint32_t param_id = d["param_id"].cast<uint32_t>();
            if (d.contains("sidecar")) {
                auto sc = d["sidecar"].cast<std::shared_ptr<PySidecar>>();
                impulse_vm_param_binding_t b{};
                impulse_vm_status_t st = impulse_sidecar_as_binding(sc->handle(), param_id, &b);
                if (st != IMPULSE_VM_OK) {
                    throw std::runtime_error(std::string("impulse_sidecar_as_binding failed: ") + impulse_vm_status_string(st));
                }
                if (d.contains("domain_id")) b.domain_id = d["domain_id"].cast<uint16_t>();
                if (d.contains("flags")) b.flags = d["flags"].cast<uint16_t>();
                bindings.push_back(b);
                continue;
            }
            if (d.contains("array")) {
                py::buffer buf = d["array"].cast<py::buffer>();
                py::buffer_info info = buf.request(false);
                if (info.ndim != 1) {
                    throw std::invalid_argument("array parameter must be 1-D");
                }
                if (info.size > 1 && info.strides[0] != info.itemsize) {
                    throw std::invalid_argument("array parameter must be C-contiguous");
                }
                impulse_vm_param_binding_t b{};
                b.param_id = param_id;
                if (d.contains("domain_id")) b.domain_id = d["domain_id"].cast<uint16_t>();
                b.flags = d.contains("flags")
                              ? d["flags"].cast<uint16_t>()
                              : static_cast<uint16_t>(IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL);
                b.count = static_cast<uint32_t>(info.size);
                b.data_ptr = info.ptr;
                if (d.contains("kind")) {
                    b.kind = d["kind"].cast<uint32_t>();
                    if (b.kind == IMPULSE_VM_PARAM_FRONTIER_BITSET && d.contains("domain_card")) {
                        b.count = d["domain_card"].cast<uint32_t>();
                    }
                } else if (info.format == py::format_descriptor<float>::format()) {
                    b.kind = IMPULSE_VM_PARAM_VEC_F32;
                } else if (info.format == py::format_descriptor<double>::format()) {
                    b.kind = IMPULSE_VM_PARAM_VEC_F64;
                } else if (info.format == py::format_descriptor<int64_t>::format() || info.format == "q" || (info.format == "l" && info.itemsize == 8)) {
                    b.kind = IMPULSE_VM_PARAM_VEC_I64;
                } else if (info.format == py::format_descriptor<uint64_t>::format() || info.format == "Q" || (info.format == "L" && info.itemsize == 8)) {
                    b.kind = IMPULSE_VM_PARAM_VEC_U64;
                } else {
                    throw std::invalid_argument("Unsupported array dtype format: " + info.format);
                }
                pinned_buffers.push_back(std::move(info));
                bindings.push_back(b);
                continue;
            }
            impulse_vm_param_binding_t b{};
            b.param_id = param_id;
            b.kind = d["kind"].cast<uint32_t>();
            if (d.contains("domain_id")) b.domain_id = d["domain_id"].cast<uint16_t>();
            if (d.contains("flags")) b.flags = d["flags"].cast<uint16_t>();
            if (b.kind == IMPULSE_VM_PARAM_FRONTIER_IDS || b.kind == IMPULSE_VM_PARAM_VEC_U64) {
                const char* key = d.contains("values") ? "values" : "ids";
                owned_u64_bufs.push_back(d[key].cast<std::vector<uint64_t>>());
                b.count = static_cast<uint32_t>(owned_u64_bufs.back().size());
                b.data_ptr = owned_u64_bufs.back().data();
            } else if (b.kind == IMPULSE_VM_PARAM_VEC_I64) {
                const char* key = d.contains("values") ? "values" : "ids";
                owned_i64_bufs.push_back(d[key].cast<std::vector<int64_t>>());
                b.count = static_cast<uint32_t>(owned_i64_bufs.back().size());
                b.data_ptr = owned_i64_bufs.back().data();
            } else if (b.kind == IMPULSE_VM_PARAM_VEC_F64) {
                owned_f64_bufs.push_back(d["values"].cast<std::vector<double>>());
                b.count = static_cast<uint32_t>(owned_f64_bufs.back().size());
                b.data_ptr = owned_f64_bufs.back().data();
            } else if (b.kind == IMPULSE_VM_PARAM_SCALAR_STR) {
                owned_str_bufs.push_back(d["str_val"].cast<std::string>());
                b.count = static_cast<uint32_t>(owned_str_bufs.back().size());
                b.data_ptr = owned_str_bufs.back().data();
            } else if (d.contains("scalar_i64")) {
                int64_t v = d["scalar_i64"].cast<int64_t>();
                b.scalar_bits = static_cast<uint64_t>(v);
            } else if (d.contains("scalar_f64")) {
                double v = d["scalar_f64"].cast<double>();
                uint64_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                b.scalar_bits = bits;
            } else if (d.contains("scalar_bits")) {
                b.scalar_bits = d["scalar_bits"].cast<uint64_t>();
            }
            bindings.push_back(b);
        }

        impulse_vm_params_t params{};
        params.gas_limit = gas_limit;
        params.bindings = bindings.empty() ? nullptr : bindings.data();
        params.binding_count = static_cast<uint32_t>(bindings.size());

        size_t out_bytes = 0;
        impulse_vm_status_t rc;
        {
            py::gil_scoped_release release;
            rc = impulse_vm_execute(
                prog.data(), prog.size(), s_ptr, &params, ws_, nullptr, 0, &out_bytes);
        }
        return rc;
    }

    uint32_t output_count() const {
        return ws_ ? impulse_vm_get_output_count(ws_) : 0;
    }

    py::dict get_output(uint16_t slot) const {
        if (!ws_) throw std::runtime_error("VmWorkspace has been destroyed");
        impulse_vm_output_view_t view{};
        int rc = impulse_vm_get_output(ws_, slot, &view);
        if (rc == 0) {
            throw std::out_of_range("Output slot " + std::to_string(slot) + " unavailable");
        }
        auto is_lane_valid = [&](uint32_t i) -> bool {
            if (!view.valid_bits) return true;
            return ((view.valid_bits[i >> 6] >> (i & 63u)) & 1ULL) != 0ULL;
        };
        py::dict res;
        res["slot"] = view.slot;
        res["elem_tag"] = view.elem_tag;
        res["length"] = view.length;
        if ((view.elem_tag == 0 || view.elem_tag == 1) && view.i64_data) {
            py::list vals;
            for (uint32_t i = 0; i < view.length; ++i) {
                if (!is_lane_valid(i)) {
                    vals.append(py::none());
                } else if (view.elem_tag == 1) {
                    vals.append(py::int_(static_cast<uint64_t>(view.i64_data[i])));
                } else {
                    vals.append(py::int_(view.i64_data[i]));
                }
            }
            res["data"] = vals;
        } else if (view.elem_tag == 4 && view.f64_data) {
            py::list vals;
            for (uint32_t i = 0; i < view.length; ++i) {
                if (!is_lane_valid(i)) {
                    vals.append(py::none());
                } else {
                    vals.append(py::float_(view.f64_data[i]));
                }
            }
            res["data"] = vals;
        } else if (view.elem_tag == 6 && view.bool_data_bits) {
            py::list vals;
            for (uint32_t i = 0; i < view.length; ++i) {
                if (!is_lane_valid(i)) {
                    vals.append(py::none());
                } else {
                    bool b = ((view.bool_data_bits[i >> 6] >> (i & 63u)) & 1ULL) != 0ULL;
                    vals.append(py::bool_(b));
                }
            }
            res["data"] = vals;
        } else if (view.elem_tag == 7) {
            py::list vals;
            for (uint32_t i = 0; i < view.length; ++i) {
                const char* ptr = nullptr;
                uint32_t len = 0;
                int valid = 0;
                if (impulse_vm_get_output_str(ws_, slot, i, &ptr, &len, &valid) != 0 && valid && ptr) {
                    vals.append(py::str(ptr, len));
                } else {
                    vals.append(py::none());
                }
            }
            res["data"] = vals;
        }
        return res;
    }

    std::pair<uint64_t, uint64_t> compute_ictx_v2() const {
        if (!ws_) throw std::runtime_error("VmWorkspace has been destroyed");
        impulse_vm_ictx_v2_t d = impulse_vm_compute_ictx_v2(ws_);
        return {d.logical_hash, d.physical_hash};
    }

    void export_output_vec(
        uint32_t output_index,
        const std::string& path,
        const std::string& format = "raw",
        const std::string& dtype = "auto",
        bool atomic = true,
        bool strict_no_nulls = false,
        int64_t int_null_sentinel = 0,
        const std::optional<std::string>& valid_bits_path = std::nullopt
    ) const {
        if (!ws_) throw std::runtime_error("VmWorkspace has been destroyed");
        impulse_sidecar_export_opts_t opts{};
        opts.struct_size = sizeof(opts);
        if (format == "raw") opts.format = IMPULSE_SIDECAR_FMT_RAW;
        else if (format == "npy") opts.format = IMPULSE_SIDECAR_FMT_NPY;
        else throw std::invalid_argument("format must be 'raw' or 'npy'");
        opts.target_dtype = static_cast<uint32_t>(parse_sidecar_dtype(dtype));
        if (atomic) opts.flags |= IMPULSE_SIDECAR_EXPORT_ATOMIC;
        if (strict_no_nulls) opts.flags |= IMPULSE_SIDECAR_EXPORT_STRICT_NO_NULLS;
        opts.int_null_sentinel = int_null_sentinel;
        opts.valid_bits_path = valid_bits_path.has_value() ? valid_bits_path->c_str() : nullptr;

        impulse_vm_status_t st;
        {
            py::gil_scoped_release release;
            st = impulse_vm_export_output_vec(ws_, output_index, path.c_str(), &opts);
        }
        if (st != IMPULSE_VM_OK) {
            throw std::runtime_error(std::string("impulse_vm_export_output_vec failed: ") + impulse_vm_status_string(st));
        }
    }

    void export_frontier(
        uint8_t f_reg,
        const std::string& path,
        const std::string& format = "raw",
        const std::string& dtype = "auto",
        bool atomic = true
    ) const {
        if (!ws_) throw std::runtime_error("VmWorkspace has been destroyed");
        impulse_sidecar_export_opts_t opts{};
        opts.struct_size = sizeof(opts);
        if (format == "raw") opts.format = IMPULSE_SIDECAR_FMT_RAW;
        else if (format == "npy") opts.format = IMPULSE_SIDECAR_FMT_NPY;
        else throw std::invalid_argument("format must be 'raw' or 'npy'");
        opts.target_dtype = static_cast<uint32_t>(parse_sidecar_dtype(dtype));
        if (atomic) opts.flags |= IMPULSE_SIDECAR_EXPORT_ATOMIC;

        impulse_vm_status_t st;
        {
            py::gil_scoped_release release;
            st = impulse_vm_export_frontier(ws_, f_reg, path.c_str(), &opts);
        }
        if (st != IMPULSE_VM_OK) {
            throw std::runtime_error(std::string("impulse_vm_export_frontier failed: ") + impulse_vm_status_string(st));
        }
    }

private:
    void* buf_ = nullptr;
    size_t cap_ = 0;
    impulse_vm_workspace_t* ws_ = nullptr;
};

class PyStatement {
public:
    PyStatement(const PyImpulseSnapshot& snapshot, const std::string& query_text)
        : lease_(snapshot.lease()) {
        if (!lease_ || !lease_->handle) throw std::runtime_error("Snapshot is closed");
        int rc = impulse_stmt_prepare(lease_->handle, query_text.c_str(), &stmt_);
        if (rc != 0 || !stmt_) {
            throw std::runtime_error("impulse_stmt_prepare failed: status=" + std::to_string(rc));
        }
        size_t req = impulse_stmt_buffer_size(stmt_);
        buf_.resize(req > 0 ? req : 1024 * 1024);
    }

    ~PyStatement() { finalize(); }

    void finalize() {
        if (stmt_) {
            impulse_stmt_finalize(stmt_);
            stmt_ = nullptr;
        }
        lease_.reset();
    }

    void bind_node(const std::string& name, uint64_t node_id) {
        if (!stmt_) throw std::runtime_error("Statement finalized");
        impulse_stmt_bind_node(stmt_, name.c_str(), node_id);
    }
    void bind_int(const std::string& name, int64_t val) {
        if (!stmt_) throw std::runtime_error("Statement finalized");
        impulse_stmt_bind_int(stmt_, name.c_str(), val);
    }
    void bind_float(const std::string& name, double val) {
        if (!stmt_) throw std::runtime_error("Statement finalized");
        impulse_stmt_bind_float(stmt_, name.c_str(), val);
    }
    void bind_str(const std::string& name, const std::string& val) {
        if (!stmt_) throw std::runtime_error("Statement finalized");
        impulse_stmt_bind_str(stmt_, name.c_str(), val.c_str());
    }

    int execute() {
        if (!stmt_) throw std::runtime_error("Statement finalized");
        py::gil_scoped_release release;
        return impulse_stmt_execute(stmt_, buf_.data(), buf_.size());
    }

    size_t row_count() const { return stmt_ ? impulse_stmt_row_count(stmt_) : 0; }
    uint32_t column_count() const { return stmt_ ? impulse_stmt_column_count(stmt_) : 0; }
    std::vector<uint64_t> column_u64(uint32_t col_idx = 0) const {
        if (!stmt_) return {};
        size_t n = impulse_stmt_row_count(stmt_);
        const uint64_t* ptr = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt_, col_idx));
        if (!ptr || n == 0) return {};
        return std::vector<uint64_t>(ptr, ptr + n);
    }

private:
    std::shared_ptr<SnapshotLease> lease_;
    impulse_stmt_t* stmt_ = nullptr;
    std::vector<uint8_t> buf_;
};


PYBIND11_MODULE(_impulse_native, m) {
    m.doc() = "Impulse Graph Engine Native C-ABI & v0.11 Bytecode VM Python Extension";

    py::module_ op = m.def_submodule("opcodes", "ImpulseVM v0.11 Bytecode Opcodes");
    for (size_t i = 0; i < 256; ++i) {
        const auto& meta = impulse::vm::kOpcodeMeta[i];
        if (meta.defined && !meta.name.empty()) {
            op.attr(std::string(meta.name).c_str()) = static_cast<uint8_t>(i);
        }
    }

    py::enum_<impulse::vm::Status>(m, "VmStatus")
        .value("OK", impulse::vm::Status::IMPULSE_VM_OK)
        .value("ERR_INVALID_OPCODE", impulse::vm::Status::IMPULSE_VM_ERR_INVALID_OPCODE)
        .value("ERR_OUT_OF_BOUNDS", impulse::vm::Status::IMPULSE_VM_ERR_OUT_OF_BOUNDS)
        .value("ERR_NULL_SNAPSHOT", impulse::vm::Status::IMPULSE_VM_ERR_NULL_SNAPSHOT)
        .value("ERR_STACK_OVERFLOW", impulse::vm::Status::IMPULSE_VM_ERR_STACK_OVERFLOW)
        .value("ERR_STACK_UNDERFLOW", impulse::vm::Status::IMPULSE_VM_ERR_STACK_UNDERFLOW)
        .value("ERR_INVALID_OPERAND", impulse::vm::Status::IMPULSE_VM_ERR_INVALID_OPERAND)
        .value("ERR_USER_THROW", impulse::vm::Status::IMPULSE_VM_ERR_USER_THROW)
        .value("ERR_ASSERTION_FAILED", impulse::vm::Status::IMPULSE_VM_ERR_ASSERTION_FAILED)
        .value("ERR_TRAP", impulse::vm::Status::IMPULSE_VM_ERR_TRAP)
        .value("ERR_DOMAIN_MISMATCH", impulse::vm::Status::IMPULSE_VM_ERR_DOMAIN_MISMATCH)
        .value("ERR_BUFFER_OVERFLOW", impulse::vm::Status::IMPULSE_VM_ERR_BUFFER_OVERFLOW)
        .value("ERR_FLOATING_POINT", impulse::vm::Status::IMPULSE_VM_ERR_FLOATING_POINT)
        .value("ERR_GAS_EXHAUSTED", impulse::vm::Status::IMPULSE_VM_ERR_GAS_EXHAUSTED)
        .value("ERR_TYPE_MISMATCH", impulse::vm::Status::IMPULSE_VM_ERR_TYPE_MISMATCH)
        .value("ERR_VALIDATION_FAILED", impulse::vm::Status::IMPULSE_VM_ERR_VALIDATION_FAILED)
        .value("ERR_ARITHMETIC_OVERFLOW", impulse::vm::Status::IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW)
        .value("ERR_DIV_BY_ZERO", impulse::vm::Status::IMPULSE_VM_ERR_DIV_BY_ZERO)
        .value("ERR_IO", impulse::vm::Status::IMPULSE_VM_ERR_IO)
        .value("ERR_ALIGNMENT", impulse::vm::Status::IMPULSE_VM_ERR_ALIGNMENT)
        .export_values();

    m.attr("ATTR_TYPE_BOOL") = static_cast<uint8_t>(0x0F);
    m.attr("ATTR_TYPE_DECIMAL64") = static_cast<uint8_t>(0x15);
    m.attr("IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW") = static_cast<uint32_t>(IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW);
    m.attr("IMPULSE_VM_ERR_DIV_BY_ZERO") = static_cast<uint32_t>(IMPULSE_VM_ERR_DIV_BY_ZERO);
    m.attr("IMPULSE_VM_ERR_IO") = static_cast<uint32_t>(IMPULSE_VM_ERR_IO);
    m.attr("IMPULSE_VM_ERR_ALIGNMENT") = static_cast<uint32_t>(IMPULSE_VM_ERR_ALIGNMENT);
    m.attr("IMPULSE_VM_PARAM_VEC_F32") = static_cast<uint32_t>(IMPULSE_VM_PARAM_VEC_F32);
    m.attr("IMPULSE_VM_PARAM_FRONTIER_BITSET") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FRONTIER_BITSET);
    m.attr("IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND);
    m.attr("IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY);
    m.attr("IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL);
    m.attr("IMPULSE_VM_PARAM_FLAG_RELATION_BOUND") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FLAG_RELATION_BOUND);
    m.attr("IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64);
    m.attr("IMPULSE_VM_PARAM_FLAG_NAN_REJECT") = static_cast<uint32_t>(IMPULSE_VM_PARAM_FLAG_NAN_REJECT);
    m.attr("OP_SCALAR_DECIMAL_ALU") = static_cast<uint8_t>(0x15);
    m.attr("OP_VEC_DECIMAL_ALU") = static_cast<uint8_t>(0x58);

    m.def("validate_bytecode", [](const py::bytes& impb_bytes) {
        std::string prog = impb_bytes;
        impulse_vm_validation_t v = impulse_vm_validate(prog.data(), prog.size());
        return std::make_pair(v.status, v.bad_pc);
    }, py::arg("impb_bytes"));

    m.def("plan_memory", [](const py::bytes& impb_bytes, const PyImpulseSnapshot* snap, uint16_t max_dop) {
        std::string prog = impb_bytes;
        const impulse_snapshot_t* s_ptr = snap ? snap->raw_handle() : nullptr;
        impulse_vm_memory_plan_t plan{};
        impulse_vm_status_t rc = impulse_vm_plan_memory(prog.data(), prog.size(), s_ptr, max_dop, &plan);
        if (rc != IMPULSE_VM_OK) {
            throw std::runtime_error("impulse_vm_plan_memory failed: status=" + std::to_string(rc));
        }
        py::dict d;
        d["min_scratch_bytes"] = plan.min_scratch_bytes;
        d["guaranteed_scratch_bytes"] = plan.guaranteed_scratch_bytes;
        d["max_result_bytes"] = plan.max_result_bytes;
        return d;
    }, py::arg("impb_bytes"), py::arg("snapshot") = nullptr, py::arg("max_dop") = 1);

    py::class_<PyVmWorkspace>(m, "VmWorkspace")
        .def(py::init<size_t>(), py::arg("scratch_bytes") = 4 * 1024 * 1024)
        .def("destroy", &PyVmWorkspace::destroy)
        .def("__enter__", [](PyVmWorkspace& self) { return &self; })
        .def("__exit__", [](PyVmWorkspace& self, py::object, py::object, py::object) { self.destroy(); })
        .def("execute", &PyVmWorkspace::execute,
             py::arg("impb_bytes"), py::arg("snapshot") = nullptr,
             py::arg("seed_ids") = std::vector<uint64_t>{},
             py::arg("domain_id") = 0, py::arg("gas_limit") = UINT64_MAX)
        .def("execute_params", &PyVmWorkspace::execute_params,
             py::arg("impb_bytes"), py::arg("snapshot") = nullptr,
             py::arg("bindings") = py::list(),
             py::arg("gas_limit") = UINT64_MAX)
        .def("output_count", &PyVmWorkspace::output_count)
        .def("get_output", &PyVmWorkspace::get_output, py::arg("slot"))
        .def("compute_ictx_v2", &PyVmWorkspace::compute_ictx_v2)
        .def("export_output_vec", &PyVmWorkspace::export_output_vec,
             py::arg("output_index"), py::arg("path"),
             py::arg("format") = "raw", py::arg("dtype") = "auto",
             py::arg("atomic") = true, py::arg("strict_no_nulls") = false,
             py::arg("int_null_sentinel") = 0, py::arg("valid_bits_path") = std::nullopt)
        .def("export_frontier", &PyVmWorkspace::export_frontier,
             py::arg("f_reg"), py::arg("path"),
             py::arg("format") = "raw", py::arg("dtype") = "auto",
             py::arg("atomic") = true);

    py::class_<PySidecar, std::shared_ptr<PySidecar>>(m, "Sidecar")
        .def_static("open_raw", &PySidecar::open_raw,
                    py::arg("path"), py::arg("dtype"),
                    py::arg("snapshot") = nullptr,
                    py::arg("domain_id") = IMPULSE_SIDECAR_DOMAIN_UNBOUND,
                    py::arg("io_mode") = "mmap",
                    py::arg("nan_policy") = "as_null",
                    py::arg("valid_bits_path") = std::nullopt,
                    py::arg("relation_bound") = false,
                    py::arg("strict_align_64") = false)
        .def_static("open_raw_range", &PySidecar::open_raw_range,
                    py::arg("path"), py::arg("byte_offset"), py::arg("byte_len"), py::arg("dtype"),
                    py::arg("snapshot") = nullptr,
                    py::arg("domain_id") = IMPULSE_SIDECAR_DOMAIN_UNBOUND,
                    py::arg("io_mode") = "mmap",
                    py::arg("nan_policy") = "as_null",
                    py::arg("valid_bits_path") = std::nullopt,
                    py::arg("relation_bound") = false,
                    py::arg("strict_align_64") = false)
        .def_static("open_npy", &PySidecar::open_npy,
                    py::arg("path"),
                    py::arg("snapshot") = nullptr,
                    py::arg("domain_id") = IMPULSE_SIDECAR_DOMAIN_UNBOUND,
                    py::arg("io_mode") = "mmap",
                    py::arg("nan_policy") = "as_null",
                    py::arg("valid_bits_path") = std::nullopt,
                    py::arg("relation_bound") = false,
                    py::arg("strict_align_64") = false)
        .def_property_readonly("dtype", &PySidecar::dtype)
        .def_property_readonly("count", &PySidecar::count)
        .def("close", &PySidecar::close)
        .def("__enter__", [](std::shared_ptr<PySidecar> self) { return self; })
        .def("__exit__", [](PySidecar& self, py::object, py::object, py::object) { self.close(); });

    py::class_<PyCompositeBuilder>(m, "CompositeBuilder")
        .def(py::init<const PyImpulseSnapshot&>(), py::arg("base_snapshot"))
        .def("attach_domain_attr", &PyCompositeBuilder::attach_domain_attr,
             py::arg("domain_id"), py::arg("attr_name"), py::arg("src"),
             py::arg("nan_policy") = "as_null", py::arg("strict_align_64") = false)
        .def("attach_edge_attr", &PyCompositeBuilder::attach_edge_attr,
             py::arg("relation_id"), py::arg("attr_name"), py::arg("src"),
             py::arg("nan_policy") = "as_null", py::arg("strict_align_64") = false)
        .def("attach_relation_csr", &PyCompositeBuilder::attach_relation_csr,
             py::arg("relation_name"), py::arg("src_domain_id"), py::arg("tgt_domain_id"),
             py::arg("csr_off"), py::arg("csr_col"),
             py::arg("csc_off") = std::nullopt, py::arg("csc_col") = std::nullopt,
             py::arg("csc_edge_ids") = std::nullopt)
        .def("build", &PyCompositeBuilder::build);

    py::class_<PyStatement>(m, "Statement")
        .def(py::init<const PyImpulseSnapshot&, const std::string&>(), py::arg("snapshot"), py::arg("query_text"))
        .def("finalize", &PyStatement::finalize)
        .def("bind_node", &PyStatement::bind_node, py::arg("name"), py::arg("node_id"))
        .def("bind_int", &PyStatement::bind_int, py::arg("name"), py::arg("val"))
        .def("bind_float", &PyStatement::bind_float, py::arg("name"), py::arg("val"))
        .def("bind_str", &PyStatement::bind_str, py::arg("name"), py::arg("val"))
        .def("execute", &PyStatement::execute)
        .def("row_count", &PyStatement::row_count)
        .def("column_count", &PyStatement::column_count)
        .def("column_u64", &PyStatement::column_u64, py::arg("col_idx") = 0);

    py::class_<PySnapshotBufferView>(m, "_SnapshotBufferView", py::buffer_protocol())
        .def_buffer([](PySnapshotBufferView& v) -> py::buffer_info {
            return py::buffer_info(
                const_cast<void*>(v.ptr),
                sizeof(uint8_t),
                py::format_descriptor<uint8_t>::format(),
                1,
                {v.size},
                {sizeof(uint8_t)},
                /*readonly=*/true
            );
        });

    py::class_<PyImpulseSnapshot>(m, "Snapshot")
        .def(py::init<const std::string&>(), py::arg("path"))
        .def("close", &PyImpulseSnapshot::close)
        .def("__enter__", [](PyImpulseSnapshot& self) { return &self; })
        .def("__exit__", [](PyImpulseSnapshot& self, py::object, py::object, py::object) { self.close(); })
        .def("header", &PyImpulseSnapshot::header)
        .def("file_size", &PyImpulseSnapshot::file_size)
        .def("sha256", &PyImpulseSnapshot::sha256)
        .def("domain_count", &PyImpulseSnapshot::domain_count)
        .def("get_domain", &PyImpulseSnapshot::get_domain, py::arg("index"))
        .def("get_domain_attribute_count", &PyImpulseSnapshot::get_domain_attribute_count, py::arg("domain_index"))
        .def("get_domain_attribute_info", &PyImpulseSnapshot::get_domain_attribute_info, py::arg("domain_index"), py::arg("attribute_index"))
        .def("relation_count", &PyImpulseSnapshot::relation_count)
        .def("get_relation", &PyImpulseSnapshot::get_relation, py::arg("index"))
        .def("index_count", &PyImpulseSnapshot::index_count)
        .def("metadata_count", &PyImpulseSnapshot::metadata_count)
        .def("get_index", &PyImpulseSnapshot::get_index, py::arg("index"))
        .def("metadata", &PyImpulseSnapshot::metadata)
        .def("get_metadata", &PyImpulseSnapshot::get_metadata, py::arg("key"))
        .def("get_buffer", &PyImpulseSnapshot::get_buffer, py::arg("offset"), py::arg("size"))
        .def("get_csr_row_offsets", &PyImpulseSnapshot::get_csr_row_offsets, py::arg("index"))
        .def("get_csr_col_indices", &PyImpulseSnapshot::get_csr_col_indices, py::arg("index"))
        .def("get_csc_row_offsets", &PyImpulseSnapshot::get_csc_row_offsets, py::arg("index"))
        .def("get_csc_col_indices", &PyImpulseSnapshot::get_csc_col_indices, py::arg("index"))
        .def("get_attribute_data", &PyImpulseSnapshot::get_attribute_data, py::arg("relation_index"), py::arg("attribute_index"))
        .def("get_attribute_offsets", &PyImpulseSnapshot::get_attribute_offsets, py::arg("relation_index"), py::arg("attribute_index"))
        .def("get_attribute_info", &PyImpulseSnapshot::get_attribute_info, py::arg("relation_index"), py::arg("attribute_index"))
        .def("sample_neighbors", &PyImpulseSnapshot::sample_neighbors,
             py::arg("relation_index"), py::arg("nodes"), py::arg("k_samples"), py::arg("seed") = 42)
        .def("is_reachable", &PyImpulseSnapshot::is_reachable,
             py::arg("relation_index"), py::arg("src_id"), py::arg("tgt_id"))
        .def("resolve_key", &PyImpulseSnapshot::resolve_key,
             py::arg("domain_id"), py::arg("node_id"))
        .def("resolve_dense_id", &PyImpulseSnapshot::resolve_dense_id,
             py::arg("domain_id"), py::arg("key"));

    py::class_<PyImpulseWriter>(m, "Writer")
        .def(py::init<const std::string&, uint64_t>(), py::arg("output_path"), py::arg("global_features") = IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED)
        .def("destroy", &PyImpulseWriter::destroy)
        .def("__enter__", [](PyImpulseWriter& self) { return &self; })
        .def("__exit__", [](PyImpulseWriter& self, py::object, py::object, py::object) { self.destroy(); })
        .def("add_domain", &PyImpulseWriter::add_domain, py::arg("domain_id"), py::arg("key_type"), py::arg("name"))
        .def("set_domain_node_count", &PyImpulseWriter::set_domain_node_count, py::arg("domain_index"), py::arg("node_count"))
        .def("set_domain_key_attr", &PyImpulseWriter::set_domain_key_attr, py::arg("domain_index"), py::arg("key_attr_index"))
        .def("add_domain_attribute", &PyImpulseWriter::add_domain_attribute,
             py::arg("domain_index"), py::arg("name"), py::arg("type_code"),
             py::arg("dimension"), py::arg("data"), py::arg("offsets") = py::none())
        .def("add_domain_attribute_decimal64", &PyImpulseWriter::add_domain_attribute_decimal64,
             py::arg("domain_index"), py::arg("name"), py::arg("type_code"),
             py::arg("dimension"), py::arg("precision"), py::arg("scale"), py::arg("data"))
        .def("add_relation", &PyImpulseWriter::add_relation,
             py::arg("src_domain_id"), py::arg("tgt_domain_id"), py::arg("encoding_type"),
             py::arg("node_count"), py::arg("edge_count"), py::arg("section_features"),
             py::arg("row_offsets"), py::arg("col_indices"))
        .def("add_relation_ex", &PyImpulseWriter::add_relation_ex,
             py::arg("src_domain_id"), py::arg("tgt_domain_id"), py::arg("encoding_type"),
             py::arg("node_count"), py::arg("edge_count"), py::arg("section_features"),
             py::arg("csr_row_offsets"), py::arg("csr_col_indices"),
             py::arg("csc_row_offsets") = py::none(), py::arg("csc_col_indices") = py::none(),
             py::arg("name") = "")
        .def("set_relation_name", &PyImpulseWriter::set_relation_name,
             py::arg("relation_index"), py::arg("name"))
        .def("add_attribute", &PyImpulseWriter::add_attribute,
             py::arg("relation_index"), py::arg("name"), py::arg("type_code"),
             py::arg("dimension"), py::arg("data"), py::arg("offsets") = py::none())
        .def("add_attribute_decimal64", &PyImpulseWriter::add_attribute_decimal64,
             py::arg("relation_index"), py::arg("name"), py::arg("type_code"),
             py::arg("dimension"), py::arg("precision"), py::arg("scale"), py::arg("data"))
        .def("set_metadata", &PyImpulseWriter::set_metadata, py::arg("key"), py::arg("value"))
        .def("add_index", &PyImpulseWriter::add_index,
             py::arg("domain_id"), py::arg("relation_id"), py::arg("attribute_index"),
             py::arg("index_type"), py::arg("index_name"), py::arg("index_data"),
             py::arg("payload_feature_mask") = 0)
        .def("finalize", &PyImpulseWriter::finalize);

    m.def("parse_cel", [](const std::string& expr) -> std::string {
        impulse::cel::Parser parser(expr);
        auto ast = parser.parse();
        if (!ast) {
            throw std::invalid_argument("Failed to parse CEL expression: " + expr);
        }
        return impulse::cel::CelCompiler::to_impscheme(ast);
    }, py::arg("expression"), "Parse a Google CEL expression and compile to ImpScheme IR");

    m.def("optimize_cel", [](const std::string& expr) -> std::string {
        impulse::cel::Parser parser(expr);
        auto ast = parser.parse();
        if (!ast) {
            throw std::invalid_argument("Failed to parse CEL expression: " + expr);
        }
        auto optimized = impulse::cel::AstOptimizer::optimize(ast);
        return impulse::cel::CelCompiler::to_impscheme(optimized);
    }, py::arg("expression"), "Parse, optimize, and constant-fold a Google CEL expression into ImpScheme IR");

    auto pack_compile_result = [](const impulse::compiler::ImpScmCompileResult& res) -> py::dict {
        py::dict out;
        out["impb_bytes"] = py::bytes(
            reinterpret_cast<const char*>(res.impb_bytes.data()),
            res.impb_bytes.size()
        );
        out["param_name_to_id"] = res.param_name_to_id;
        out["output_names"] = res.output_names;
        py::list pschema;
        for (const auto& pm : res.param_schema) {
            py::dict d;
            d["name"] = pm.name;
            d["param_id"] = pm.param_id;
            d["type"] = pm.type;
            d["is_decimal"] = pm.is_decimal;
            d["precision"] = pm.precision;
            d["scale"] = pm.scale;
            d["domain_id"] = pm.domain_id;
            pschema.append(d);
        }
        out["param_schema"] = pschema;
        py::list oschema;
        for (const auto& om : res.output_schema) {
            py::dict d;
            d["name"] = om.name;
            d["type"] = om.type;
            d["collect_kind"] = om.collect_kind;
            d["is_decimal"] = om.is_decimal;
            d["precision"] = om.precision;
            d["scale"] = om.scale;
            oschema.append(d);
        }
        out["output_schema"] = oschema;
        return out;
    };

    m.def("compile_impscm", [pack_compile_result](
        const std::string& source,
        const PyImpulseSnapshot* snapshot,
        bool enable_optimizations
    ) -> py::dict {
        const impulse_snapshot_t* s_ptr = snapshot ? snapshot->raw_handle() : nullptr;
        auto res = impulse::compiler::ImpScmCompiler::compile(source, s_ptr, enable_optimizations);
        return pack_compile_result(res);
    }, py::arg("source"), py::arg("snapshot") = nullptr, py::arg("enable_optimizations") = true,
       "Compile an ImpScheme v0.11 (query ...) program into validated .impb bytecode with schema metadata");

    m.def("compile_impk", [pack_compile_result](
        const std::string& script,
        const PyImpulseSnapshot* snapshot,
        bool enable_optimizations
    ) -> py::dict {
        const impulse_snapshot_t* s_ptr = snapshot ? snapshot->raw_handle() : nullptr;
        std::string scm = impulse::impk::ImpKCompiler::lower_to_impscm(script, s_ptr);
        auto res = impulse::compiler::ImpScmCompiler::compile(scm, s_ptr, enable_optimizations);
        return pack_compile_result(res);
    }, py::arg("script"), py::arg("snapshot") = nullptr, py::arg("enable_optimizations") = true,
       "Compile an ImpK (.impk) script into validated v0.11 .impb bytecode with schema metadata");

    m.def("compile_cypher", [pack_compile_result](
        const std::string& cypher,
        const PyImpulseSnapshot* snapshot,
        const py::dict& param_types,
        bool enable_optimizations,
        const py::dict& catalog,
        const std::string& default_start_domain
    ) -> py::dict {
        auto to_upper_ascii = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return s;
        };
        auto validate_ps = [](int p, int s) {
            if (p < 1 || p > 18 || s < 0 || s > p) {
                throw std::invalid_argument(
                    "Invalid DECIMAL(" + std::to_string(p) + ", " + std::to_string(s) +
                    "): require 1 <= P <= 18 and 0 <= S <= P");
            }
        };
        std::unordered_map<std::string, impulse::compiler::CypherCompiler::ParamTypeSpec> pmap;
        for (auto item : param_types) {
            std::string key = py::str(item.first);
            py::handle val = item.second;
            impulse::compiler::CypherCompiler::ParamTypeSpec spec{};
            if (py::isinstance<py::dict>(val)) {
                py::dict vd = val.cast<py::dict>();
                spec.type = to_upper_ascii(vd["type"].cast<std::string>());
                if (spec.type == "DECIMAL") {
                    int p = vd.contains("precision") ? vd["precision"].cast<int>() : 18;
                    int s = vd.contains("scale") ? vd["scale"].cast<int>() : 0;
                    validate_ps(p, s);
                    spec.precision = static_cast<uint16_t>(p);
                    spec.scale = static_cast<uint8_t>(s);
                }
                if (vd.contains("domain")) spec.domain_name = vd["domain"].cast<std::string>();
            } else if (py::isinstance<py::tuple>(val) || py::isinstance<py::list>(val)) {
                py::sequence seq = val.cast<py::sequence>();
                if (py::len(seq) >= 1) spec.type = to_upper_ascii(seq[0].cast<std::string>());
                if (spec.type == "DECIMAL") {
                    int p = (py::len(seq) >= 2) ? seq[1].cast<int>() : 18;
                    int s = (py::len(seq) >= 3) ? seq[2].cast<int>() : 0;
                    validate_ps(p, s);
                    spec.precision = static_cast<uint16_t>(p);
                    spec.scale = static_cast<uint8_t>(s);
                } else if (py::len(seq) >= 2 && (spec.type == "ID" || spec.type == "FRONTIER")) {
                    spec.domain_name = seq[1].cast<std::string>();
                }
            } else if (py::isinstance<py::str>(val)) {
                std::string s = val.cast<std::string>();
                std::string upper = to_upper_ascii(s);
                if (upper.rfind("DECIMAL(", 0) == 0 && !upper.empty() && upper.back() == ')') {
                    std::string inner = upper.substr(8, upper.size() - 9);
                    auto comma = inner.find(',');
                    if (comma == std::string::npos) {
                        throw std::invalid_argument("Invalid DECIMAL(P, S) spec: " + s);
                    }
                    int p = std::stoi(inner.substr(0, comma));
                    int sc = std::stoi(inner.substr(comma + 1));
                    validate_ps(p, sc);
                    spec.type = "DECIMAL";
                    spec.precision = static_cast<uint16_t>(p);
                    spec.scale = static_cast<uint8_t>(sc);
                } else {
                    spec.type = upper;
                }
            }
            pmap[key] = std::move(spec);
        }
        std::unordered_map<std::string, uint16_t> rel_cat;
        for (auto item : catalog) {
            std::string k = py::str(item.first);
            int rid = item.second.cast<int>();
            if (rid >= 0 && rid <= 0xFFFF) {
                rel_cat[k] = static_cast<uint16_t>(rid);
            }
        }
        const impulse_snapshot_t* s_ptr = snapshot ? snapshot->raw_handle() : nullptr;
        std::string eff_start_dom = default_start_domain;
        if (eff_start_dom.empty() && s_ptr != nullptr && impulse_snapshot_domain_count(s_ptr) > 0) {
            impulse_domain_catalog_entry_t entry{};
            const char* dname = nullptr;
            if (impulse_snapshot_get_domain_entry(s_ptr, 0, &entry, &dname) == IMPULSE_OK && dname && dname[0] != '\0') {
                eff_start_dom = dname;
            }
        }
        std::string impscm_src = impulse::compiler::CypherCompiler::lower_to_impscm(
            cypher, pmap, eff_start_dom, rel_cat);
        auto res = impulse::compiler::ImpScmCompiler::compile(impscm_src, s_ptr, enable_optimizations);
        py::dict out = pack_compile_result(res);
        out["impscm_source"] = impscm_src;
        return out;
    }, py::arg("cypher"), py::arg("snapshot") = nullptr, py::arg("param_types") = py::dict(),
       py::arg("enable_optimizations") = true, py::arg("catalog") = py::dict(),
       py::arg("default_start_domain") = std::string(),
       "Lower openCypher (with DECIMAL64 literals, CAST, and typed $params) to ImpScheme v0.11 and compile to .impb");

    m.def("compile_multilane", [](
        uint16_t domain_id,
        const std::string& mode,
        const py::list& steps,
        uint16_t min_quorum,
        bool has_req_mask,
        bool has_avoid_mask,
        int extract_lane,
        bool reduce_and
    ) -> py::bytes {
        using namespace impulse::vm;
        impulse::compiler::VmProgramBuilder b;
        // Parameter convention:
        //   param 0: VEC_U64 seed node IDs (for "seeds" and "groups")
        //   param 1: VEC_U64 lane IDs (for "groups" only)
        //   param 2: SCALAR_U64 req_mask (if has_req_mask)
        //   param 3: SCALAR_U64 avoid_mask (if has_avoid_mask)
        //   param 4+: SCALAR_U64 masks for intermediate keep_mask/prune_mask steps
        if (mode == "seeds") {
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 0, 0, 0, 0, 0, 2u /*U64*/);
            b.emit_u16(Opcode::OP_LANE_INIT_SEEDS, subop::kLANE_INIT_SEEDS_AUTO_WIDTH, 0, 0, 0, 0, 0, domain_id, 0);
        } else if (mode == "groups") {
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 0, 0, 0, 0, 0, 2u /*U64*/);
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 1, 0, 0, 0, 1, 2u /*U64*/);
            b.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, 0, 0, 1, 0, domain_id, 0);
        } else {
            throw std::invalid_argument("Unsupported multi-lane mode: " + mode);
        }

        uint8_t cur_f = 0;
        for (const auto& item : steps) {
            py::dict st = item.cast<py::dict>();
            std::string op = st["op"].cast<std::string>();
            uint8_t nxt_f = static_cast<uint8_t>(1u - (cur_f & 1u));
            if (op == "walk") {
                uint16_t rel_id = st["rel_id"].cast<uint16_t>();
                std::string dir = st.contains("dir") ? st["dir"].cast<std::string>() : "fwd";
                bool fixpoint = st.contains("fixpoint") && st["fixpoint"].cast<bool>();
                uint8_t lwsub = subop::kLANE_WALK_FWD;
                if (dir == "rev") {
                    lwsub = fixpoint ? subop::kLANE_WALK_REV_FIXPOINT_STAR : subop::kLANE_WALK_REV;
                } else if (dir == "both") {
                    lwsub = fixpoint ? subop::kLANE_WALK_BOTH_FIXPOINT_STAR : subop::kLANE_WALK_BOTH;
                } else {
                    lwsub = fixpoint ? subop::kLANE_WALK_FWD_FIXPOINT_STAR : subop::kLANE_WALK_FWD;
                }
                b.emit_u16(Opcode::OP_LANE_WALK, lwsub, 0, nxt_f, cur_f, 0, 0, rel_id, 0);
                cur_f = nxt_f;
            } else if (op == "keep_mask" || op == "prune_mask") {
                uint16_t param_id = st["param_id"].cast<uint16_t>();
                uint8_t bsub = (op == "keep_mask") ? subop::kLANE_BITWISE_KEEP_MASK : subop::kLANE_BITWISE_PRUNE_MASK;
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, 3, 0, 0, 0, param_id, 2u /*U64*/);
                b.emit(Opcode::OP_LANE_BITWISE, bsub, FLAG_SCALAR_RHS, nxt_f, cur_f, 3, 0, 0);
                cur_f = nxt_f;
            } else {
                throw std::invalid_argument("Unsupported multi-lane step op: " + op);
            }
        }

        // Terminal lowering from multi-lane frontier cur_f -> 1-bit frontier out_f
        uint8_t out_f = 2;
        if (extract_lane >= 0) {
            b.emit_u16(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_EXTRACT_LANE, 0,
                       out_f, cur_f, 0, 0, static_cast<uint16_t>(extract_lane), 0);
        } else if (reduce_and && !has_avoid_mask) {
            if (has_req_mask) {
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, 1, 0, 0, 0, 2, 2u /*U64*/);
                b.emit(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, FLAG_SCALAR_RHS,
                       out_f, cur_f, 1, 0, 0);
            } else {
                b.emit(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, 0,
                       out_f, cur_f, 0, 0, 0);
            }
        } else {
            uint8_t good_ml = cur_f;
            if (has_req_mask) {
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, 1, 0, 0, 0, 2, 2u /*U64*/);
                good_ml = 3;
                b.emit(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_KEEP_MASK, FLAG_SCALAR_RHS,
                       good_ml, cur_f, 1, 0, 0);
            }
            uint8_t good_1bit = 4;
            if (reduce_and) {
                if (has_req_mask) {
                    b.emit(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, FLAG_SCALAR_RHS,
                           good_1bit, good_ml, 1, 0, 0);
                } else {
                    b.emit(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, 0,
                           good_1bit, good_ml, 0, 0, 0);
                }
            } else {
                b.emit_u16(Opcode::OP_LANE_FILTER_QUORUM, subop::kLANE_FILTER_QUORUM_AT_LEAST, 0,
                           good_1bit, good_ml, 0, 0, min_quorum, 0);
            }
            if (has_avoid_mask) {
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, 2, 0, 0, 0, 3, 2u /*U64*/);
                uint8_t bad_ml = 5;
                uint8_t bad_1bit = 6;
                b.emit(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_KEEP_MASK, FLAG_SCALAR_RHS,
                       bad_ml, cur_f, 2, 0, 0);
                b.emit_u16(Opcode::OP_LANE_FILTER_QUORUM, subop::kLANE_FILTER_QUORUM_AT_LEAST, 0,
                           bad_1bit, bad_ml, 0, 0, 1u, 0);
                b.emit(Opcode::OP_SET_OP, subop::kSET_OP_DIFF, 0, out_f, good_1bit, bad_1bit, 0, 0);
            } else {
                out_f = good_1bit;
            }
        }

        b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, out_f, 0, 0, 0u, 0u);
        b.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = b.build_impb(0, 0, static_cast<uint16_t>(domain_id + 1u));
        impulse_vm_validation_t vst = impulse_vm_validate(impb.data(), impb.size());
        if (vst.status != IMPULSE_VM_OK) {
            throw std::runtime_error(
                "Multi-lane bytecode validation failed: status=" + std::to_string(vst.status)
            );
        }
        return py::bytes(reinterpret_cast<const char*>(impb.data()), impb.size());
    }, py::arg("domain_id"), py::arg("mode"), py::arg("steps"),
       py::arg("min_quorum") = 1, py::arg("has_req_mask") = false,
       py::arg("has_avoid_mask") = false, py::arg("extract_lane") = -1,
       py::arg("reduce_and") = false,
       "Compile a multi-lane bit-sliced SIMD pipeline (0x60..0x66) into validated v0.11 .impb bytecode");
}
