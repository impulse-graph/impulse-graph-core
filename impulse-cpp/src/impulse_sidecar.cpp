#include "impulse_sidecar.h"

#include "impulse_graph_internal.hpp"
#include "vm/vm_internal.hpp"

#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <process.h>
#else
  #include <fcntl.h>
  #include <sys/mman.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace {

constexpr size_t kChunkBytes = 256u * 1024u; // 256 KB sequential I/O buffer
constexpr uint32_t kQuietNanF32Bits = 0x7FC00000u;
constexpr uint64_t kQuietNanF64Bits = 0x7FF8000000000000ULL;

struct AlignedBuffer {
    void* ptr = nullptr;
    size_t size = 0;

    AlignedBuffer() = default;
    ~AlignedBuffer() { reset(); }

    AlignedBuffer(const AlignedBuffer&) = delete;
    AlignedBuffer& operator=(const AlignedBuffer&) = delete;

    AlignedBuffer(AlignedBuffer&& o) noexcept : ptr(o.ptr), size(o.size) {
        o.ptr = nullptr;
        o.size = 0;
    }
    AlignedBuffer& operator=(AlignedBuffer&& o) noexcept {
        if (this != &o) {
            reset();
            ptr = o.ptr;
            size = o.size;
            o.ptr = nullptr;
            o.size = 0;
        }
        return *this;
    }

    void reset() noexcept {
        if (ptr) {
#ifdef _WIN32
            _aligned_free(ptr);
#else
            std::free(ptr);
#endif
            ptr = nullptr;
            size = 0;
        }
    }

    bool alloc(size_t bytes, size_t alignment = 64u) noexcept {
        reset();
        if (bytes == 0u) return true;
        size_t aligned_bytes = (bytes + alignment - 1u) & ~(alignment - 1u);
#ifdef _WIN32
        ptr = _aligned_malloc(aligned_bytes, alignment);
#else
        if (posix_memalign(&ptr, alignment, aligned_bytes) != 0) {
            ptr = nullptr;
        }
#endif
        if (!ptr) return false;
        size = bytes;
        return true;
    }
};

struct MmapRegion {
    void* ptr = nullptr;
    size_t size = 0;
#ifdef _WIN32
    HANDLE hFile = INVALID_HANDLE_VALUE;
    HANDLE hMap = nullptr;
#endif

    MmapRegion() = default;
    ~MmapRegion() { close(); }

    MmapRegion(const MmapRegion&) = delete;
    MmapRegion& operator=(const MmapRegion&) = delete;

    MmapRegion(MmapRegion&& o) noexcept : ptr(o.ptr), size(o.size)
#ifdef _WIN32
        , hFile(o.hFile), hMap(o.hMap)
#endif
    {
        o.ptr = nullptr;
        o.size = 0;
#ifdef _WIN32
        o.hFile = INVALID_HANDLE_VALUE;
        o.hMap = nullptr;
#endif
    }

    MmapRegion& operator=(MmapRegion&& o) noexcept {
        if (this != &o) {
            close();
            ptr = o.ptr;
            size = o.size;
            o.ptr = nullptr;
            o.size = 0;
#ifdef _WIN32
            hFile = o.hFile;
            hMap = o.hMap;
            o.hFile = INVALID_HANDLE_VALUE;
            o.hMap = nullptr;
#endif
        }
        return *this;
    }

    void close() noexcept {
#ifdef _WIN32
        if (ptr) {
            UnmapViewOfFile(ptr);
            ptr = nullptr;
        }
        if (hMap) {
            CloseHandle(hMap);
            hMap = nullptr;
        }
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
#else
        if (ptr && size > 0u) {
            ::munmap(ptr, size);
        }
        ptr = nullptr;
#endif
        size = 0;
    }

    impulse_vm_status_t open_readonly(const char* path) noexcept {
        close();
        if (!path || path[0] == '\0') return IMPULSE_VM_ERR_INVALID_OPERAND;
#ifdef _WIN32
        hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return IMPULSE_VM_ERR_IO;
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(hFile, &li) || li.QuadPart < 0) {
            close();
            return IMPULSE_VM_ERR_IO;
        }
        size = static_cast<size_t>(li.QuadPart);
        if (size == 0u) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
            return IMPULSE_VM_OK;
        }
        hMap = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hMap) {
            close();
            return IMPULSE_VM_ERR_IO;
        }
        ptr = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
        if (!ptr) {
            close();
            return IMPULSE_VM_ERR_IO;
        }
        return IMPULSE_VM_OK;
#else
        int fd = ::open(path, O_RDONLY);
        if (fd < 0) return IMPULSE_VM_ERR_IO;
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            ::close(fd);
            return IMPULSE_VM_ERR_IO;
        }
        size = static_cast<size_t>(st.st_size);
        if (size == 0u) {
            ::close(fd);
            return IMPULSE_VM_OK;
        }
        void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (mapped == MAP_FAILED) {
            size = 0u;
            return IMPULSE_VM_ERR_IO;
        }
        ptr = mapped;
        return IMPULSE_VM_OK;
#endif
    }
};

impulse_vm_status_t read_file_bulk(const char* path, AlignedBuffer& out_buf) noexcept {
    if (!path || path[0] == '\0') return IMPULSE_VM_ERR_INVALID_OPERAND;
    std::FILE* fp = std::fopen(path, "rb");
    if (!fp) return IMPULSE_VM_ERR_IO;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_IO;
    }
#ifdef _WIN32
    long long fsz = _ftelli64(fp);
#else
    long long fsz = static_cast<long long>(ftello(fp));
#endif
    if (fsz < 0 || std::fseek(fp, 0, SEEK_SET) != 0) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_IO;
    }
    const size_t total = static_cast<size_t>(fsz);
    if (!out_buf.alloc(total, 64u)) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
    auto* dst = static_cast<uint8_t*>(out_buf.ptr);
    size_t pos = 0u;
    while (pos < total) {
        size_t chunk = (total - pos < kChunkBytes) ? (total - pos) : kChunkBytes;
        size_t got = std::fread(dst + pos, 1u, chunk, fp);
        if (got == 0u) {
            std::fclose(fp);
            out_buf.reset();
            return IMPULSE_VM_ERR_IO;
        }
        pos += got;
    }
    std::fclose(fp);
    return IMPULSE_VM_OK;
}

impulse_vm_status_t read_file_range_bulk(const char* path,
                                         uint64_t byte_offset,
                                         uint64_t byte_len,
                                         AlignedBuffer& out_buf) noexcept {
    if (!path || path[0] == '\0') return IMPULSE_VM_ERR_INVALID_OPERAND;
    std::FILE* fp = std::fopen(path, "rb");
    if (!fp) return IMPULSE_VM_ERR_IO;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_IO;
    }
#ifdef _WIN32
    long long fsz = _ftelli64(fp);
#else
    long long fsz = static_cast<long long>(ftello(fp));
#endif
    if (fsz < 0 || byte_offset > static_cast<uint64_t>(fsz)) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }
    const uint64_t avail = static_cast<uint64_t>(fsz) - byte_offset;
    const uint64_t want = (byte_len == 0ULL) ? avail : byte_len;
    if (want > avail) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }
#ifdef _WIN32
    if (_fseeki64(fp, static_cast<long long>(byte_offset), SEEK_SET) != 0) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_IO;
    }
#else
    if (fseeko(fp, static_cast<off_t>(byte_offset), SEEK_SET) != 0) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_IO;
    }
#endif
    const size_t total = static_cast<size_t>(want);
    if (!out_buf.alloc(total, 64u)) {
        std::fclose(fp);
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
    auto* dst = static_cast<uint8_t*>(out_buf.ptr);
    size_t pos = 0u;
    while (pos < total) {
        const size_t take = (total - pos < kChunkBytes) ? (total - pos) : kChunkBytes;
        const size_t got = std::fread(dst + pos, 1u, take, fp);
        if (got != take) {
            std::fclose(fp);
            out_buf.reset();
            return IMPULSE_VM_ERR_IO;
        }
        pos += got;
    }
    std::fclose(fp);
    return IMPULSE_VM_OK;
}

bool lookup_snapshot_domain_card(const impulse_snapshot_t* snap,
                                 uint16_t domain_id,
                                 uint64_t* out_card) noexcept {
    if (!snap || !out_card) return false;
    const uint16_t dc = impulse_snapshot_domain_count(snap);
    for (uint16_t i = 0; i < dc; ++i) {
        impulse_domain_catalog_entry_t entry{};
        if (impulse_snapshot_get_domain_entry(snap, i, &entry, nullptr) == IMPULSE_OK) {
            if (entry.domain_id == domain_id) {
                *out_card = entry.node_count;
                return true;
            }
        }
    }
    return false;
}

bool lookup_snapshot_relation_edge_count(const impulse_snapshot_t* snap,
                                         uint16_t rel_id,
                                         uint64_t* out_edges) noexcept {
    if (!snap || !out_edges) return false;
    impulse_relation_directory_entry_t entry{};
    if (impulse_snapshot_get_relation_entry(snap, rel_id, &entry) == IMPULSE_OK) {
        *out_edges = entry.edge_count;
        return true;
    }
    return false;
}

size_t dtype_elem_size(impulse_sidecar_dtype_t dtype) noexcept {
    switch (dtype) {
        case IMPULSE_SIDECAR_F32:             return 4u;
        case IMPULSE_SIDECAR_F64:             return 8u;
        case IMPULSE_SIDECAR_I64:             return 8u;
        case IMPULSE_SIDECAR_U64:             return 8u;
        case IMPULSE_SIDECAR_FRONTIER_BITSET: return 8u; // word size
        case IMPULSE_SIDECAR_FRONTIER_U32:    return 4u;
        case IMPULSE_SIDECAR_FRONTIER_U64:    return 8u;
        case IMPULSE_SIDECAR_I8:              return 1u;
        case IMPULSE_SIDECAR_I16:             return 2u;
        case IMPULSE_SIDECAR_I32:             return 4u;
        case IMPULSE_SIDECAR_U8:              return 1u;
        case IMPULSE_SIDECAR_U16:             return 2u;
        case IMPULSE_SIDECAR_U32:             return 4u;
        default:                              return 0u;
    }
}

bool check_bitset_tail_zero(const uint64_t* words, uint64_t dom_card, size_t nw) noexcept {
    if (dom_card == 0u || nw == 0u) return true;
    const uint64_t rem = dom_card & 63ULL;
    if (rem == 0ULL) return true;
    const uint64_t tail_mask = ~((1ULL << rem) - 1ULL);
    return (words[nw - 1u] & tail_mask) == 0ULL;
}

struct NpyHeaderInfo {
    impulse_sidecar_dtype_t dtype = IMPULSE_SIDECAR_DTYPE_AUTO;
    uint64_t count = 0;
    size_t data_offset = 0;
};

void skip_ws(std::string_view s, size_t& i) noexcept {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}

bool parse_py_string(std::string_view s, size_t& i, std::string& out) {
    skip_ws(s, i);
    if (i >= s.size() || (s[i] != '\'' && s[i] != '"')) return false;
    char q = s[i++];
    size_t start = i;
    while (i < s.size() && s[i] != q) {
        if (s[i] == '\\') return false; // no escapes expected in standard npy headers
        ++i;
    }
    if (i >= s.size()) return false;
    out.assign(s.substr(start, i - start));
    ++i;
    return true;
}

impulse_vm_status_t parse_npy_header(const uint8_t* raw, size_t file_size, NpyHeaderInfo& out) {
    static constexpr uint8_t kMagic[6] = {0x93u, 'N', 'U', 'M', 'P', 'Y'};
    if (file_size < 10u || std::memcmp(raw, kMagic, 6u) != 0) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    const uint8_t major = raw[6];
    const uint8_t minor = raw[7];
    size_t preamble_len = 0u;
    size_t header_len = 0u;
    if (major == 1u && minor == 0u) {
        preamble_len = 10u;
        uint16_t hl = 0;
        std::memcpy(&hl, raw + 8u, 2u);
        header_len = hl;
    } else if ((major == 2u || major == 3u) && minor == 0u) {
        if (file_size < 12u) return IMPULSE_VM_ERR_INVALID_OPERAND;
        preamble_len = 12u;
        uint32_t hl = 0;
        std::memcpy(&hl, raw + 8u, 4u);
        header_len = hl;
    } else {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (header_len == 0u || preamble_len > file_size || header_len > file_size - preamble_len) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    std::string_view hdr(reinterpret_cast<const char*>(raw + preamble_len), header_len);
    size_t i = 0u;
    skip_ws(hdr, i);
    if (i >= hdr.size() || hdr[i] != '{') return IMPULSE_VM_ERR_INVALID_OPERAND;
    ++i;

    bool has_descr = false;
    bool has_fortran = false;
    bool has_shape = false;
    std::string descr;
    bool fortran_order = false;
    uint64_t dim0 = 0;

    while (true) {
        skip_ws(hdr, i);
        if (i >= hdr.size()) return IMPULSE_VM_ERR_INVALID_OPERAND;
        if (hdr[i] == '}') {
            ++i;
            break;
        }
        std::string key;
        if (!parse_py_string(hdr, i, key)) return IMPULSE_VM_ERR_INVALID_OPERAND;
        skip_ws(hdr, i);
        if (i >= hdr.size() || hdr[i] != ':') return IMPULSE_VM_ERR_INVALID_OPERAND;
        ++i;
        skip_ws(hdr, i);

        if (key == "descr") {
            if (!parse_py_string(hdr, i, descr)) return IMPULSE_VM_ERR_INVALID_OPERAND;
            has_descr = true;
        } else if (key == "fortran_order") {
            if (hdr.substr(i, 5u) == "False") {
                fortran_order = false;
                i += 5u;
            } else if (hdr.substr(i, 4u) == "True") {
                fortran_order = true;
                i += 4u;
            } else {
                return IMPULSE_VM_ERR_INVALID_OPERAND;
            }
            has_fortran = true;
        } else if (key == "shape") {
            if (i >= hdr.size() || hdr[i] != '(') return IMPULSE_VM_ERR_INVALID_OPERAND;
            ++i;
            skip_ws(hdr, i);
            // Must be strictly 1-D tuple: (N,)
            if (i >= hdr.size() || !std::isdigit(static_cast<unsigned char>(hdr[i]))) {
                return IMPULSE_VM_ERR_INVALID_OPERAND;
            }
            uint64_t val = 0;
            while (i < hdr.size() && std::isdigit(static_cast<unsigned char>(hdr[i]))) {
                uint64_t digit = static_cast<uint64_t>(hdr[i] - '0');
                if (val > (std::numeric_limits<uint64_t>::max() - digit) / 10ULL) {
                    return IMPULSE_VM_ERR_INVALID_OPERAND;
                }
                val = val * 10ULL + digit;
                ++i;
            }
            skip_ws(hdr, i);
            if (i >= hdr.size() || hdr[i] != ',') return IMPULSE_VM_ERR_INVALID_OPERAND;
            ++i;
            skip_ws(hdr, i);
            if (i >= hdr.size() || hdr[i] != ')') return IMPULSE_VM_ERR_INVALID_OPERAND; // rejects 2D+
            ++i;
            dim0 = val;
            has_shape = true;
        } else {
            return IMPULSE_VM_ERR_INVALID_OPERAND;
        }

        skip_ws(hdr, i);
        if (i < hdr.size() && hdr[i] == ',') {
            ++i;
        } else if (i < hdr.size() && hdr[i] == '}') {
            // handled on next iteration
        } else {
            return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
    }

    if (!has_descr || !has_fortran || !has_shape) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (fortran_order) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }

    impulse_sidecar_dtype_t dt = IMPULSE_SIDECAR_DTYPE_AUTO;
    if (descr == "<f4") dt = IMPULSE_SIDECAR_F32;
    else if (descr == "<f8") dt = IMPULSE_SIDECAR_F64;
    else if (descr == "<i8") dt = IMPULSE_SIDECAR_I64;
    else if (descr == "<u8") dt = IMPULSE_SIDECAR_U64;
    else if (descr == "<u4") dt = IMPULSE_SIDECAR_FRONTIER_U32;
    else return IMPULSE_VM_ERR_TYPE_MISMATCH;

    const size_t data_off = preamble_len + header_len;
    const size_t elem_sz = dtype_elem_size(dt);
    if (dim0 > (std::numeric_limits<size_t>::max() - data_off) / elem_sz) {
        return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }
    const size_t expected_size = data_off + static_cast<size_t>(dim0) * elem_sz;
    if (file_size != expected_size) {
        return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }

    out.dtype = dt;
    out.count = dim0;
    out.data_offset = data_off;
    return IMPULSE_VM_OK;
}

bool write_all(std::FILE* fp, const void* buf, size_t bytes) noexcept {
    if (bytes == 0u) return true;
    return std::fwrite(buf, 1u, bytes, fp) == bytes;
}

std::string build_npy_v1_header(const char* descr, uint64_t count) {
    // Magic (6) + ver (2) + header_len (2) = 10 bytes preamble.
    // Pad with spaces + '\n' so total header size (10 + header_len) is a multiple of 64.
    std::string dict = "{'descr': '";
    dict += descr;
    dict += "', 'fortran_order': False, 'shape': (";
    dict += std::to_string(count);
    dict += ",), }";
    const size_t base_len = 10u + dict.size() + 1u; // +1 for trailing '\n'
    const size_t padded_total = (base_len + 63u) & ~static_cast<size_t>(63u);
    const size_t pad_spaces = padded_total - base_len;
    dict.append(pad_spaces, ' ');
    dict.push_back('\n');

    std::string out;
    out.reserve(padded_total);
    out.push_back(static_cast<char>(0x93u));
    out.append("NUMPY", 5u);
    out.push_back(static_cast<char>(1u));
    out.push_back(static_cast<char>(0u));
    const uint16_t hl = static_cast<uint16_t>(dict.size());
    out.push_back(static_cast<char>(hl & 0xFFu));
    out.push_back(static_cast<char>((hl >> 8u) & 0xFFu));
    out.append(dict);
    return out;
}

std::string make_temp_path(const char* path) {
#ifdef _WIN32
    int pid = _getpid();
#else
    long pid = static_cast<long>(::getpid());
#endif
    return std::string(path) + ".tmp." + std::to_string(pid);
}

impulse_vm_status_t finalize_output_file(std::FILE* fp, const char* final_path, const std::string& tmp_path, bool atomic) noexcept {
    if (std::fflush(fp) != 0) {
        std::fclose(fp);
        if (atomic) std::remove(tmp_path.c_str());
        return IMPULSE_VM_ERR_IO;
    }
    if (std::fclose(fp) != 0) {
        if (atomic) std::remove(tmp_path.c_str());
        return IMPULSE_VM_ERR_IO;
    }
    if (atomic) {
#ifdef _WIN32
        if (!MoveFileExA(tmp_path.c_str(), final_path, MOVEFILE_REPLACE_EXISTING)) {
            std::remove(tmp_path.c_str());
            return IMPULSE_VM_ERR_IO;
        }
#else
        if (std::rename(tmp_path.c_str(), final_path) != 0) {
            std::remove(tmp_path.c_str());
            return IMPULSE_VM_ERR_IO;
        }
#endif
    }
    return IMPULSE_VM_OK;
}

} // namespace

struct impulse_sidecar {
    mutable std::atomic<uint32_t> refcount{1u};
    impulse_sidecar_dtype_t dtype = IMPULSE_SIDECAR_DTYPE_AUTO;
    uint16_t domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND;
    uint16_t bind_flags = 0u;
    uint64_t count = 0u;

    // Backing storage: either mmap (zero-copy) or aligned buffer (IO_READ / unaligned fallback / u32->u64 widening)
    MmapRegion mmap_region;
    AlignedBuffer owned_buf;
    const void* data_ptr = nullptr;

    // Optional paired validity bitmap
    MmapRegion valid_mmap;
    AlignedBuffer valid_owned;
    const uint64_t* valid_bits = nullptr;
};

namespace {

impulse_vm_status_t load_optional_valid_bits(const char* valid_bits_path,
                                             uint32_t io_mode,
                                             uint64_t count,
                                             impulse_sidecar& sc) noexcept {
    if (!valid_bits_path || valid_bits_path[0] == '\0') return IMPULSE_VM_OK;
    const size_t expected_words = (count > 0u) ? static_cast<size_t>((count + 63ULL) >> 6) : 0u;
    const size_t expected_bytes = expected_words * sizeof(uint64_t);

    if (io_mode == IMPULSE_SIDECAR_IO_MMAP) {
        impulse_vm_status_t st = sc.valid_mmap.open_readonly(valid_bits_path);
        if (st != IMPULSE_VM_OK) return st;
        if (sc.valid_mmap.size != expected_bytes) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        sc.valid_bits = (expected_bytes > 0u) ? static_cast<const uint64_t*>(sc.valid_mmap.ptr) : nullptr;
    } else {
        impulse_vm_status_t st = read_file_bulk(valid_bits_path, sc.valid_owned);
        if (st != IMPULSE_VM_OK) return st;
        if (sc.valid_owned.size != expected_bytes) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        sc.valid_bits = (expected_bytes > 0u) ? static_cast<const uint64_t*>(sc.valid_owned.ptr) : nullptr;
    }
    return IMPULSE_VM_OK;
}

impulse_vm_status_t validate_and_finalize_sidecar(const impulse_snapshot_t* snapshot,
                                                  const impulse_sidecar_open_opts_t& opts,
                                                  const uint8_t* raw_payload,
                                                  size_t payload_bytes,
                                                  bool is_mmap_backing,
                                                  impulse_sidecar& sc) noexcept {
    const uint16_t dom_id = opts.domain_id;
    const bool rel_bound = (opts.flags & IMPULSE_VM_PARAM_FLAG_RELATION_BOUND) != 0u;
    const bool dom_bound_flag = (opts.flags & IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND) != 0u;
    if (rel_bound && dom_bound_flag) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    const bool has_scope = (snapshot != nullptr && dom_id != IMPULSE_SIDECAR_DOMAIN_UNBOUND);
    const bool has_domain = has_scope && !rel_bound;
    const bool has_relation = has_scope && rel_bound;
    if (rel_bound && (sc.dtype == IMPULSE_SIDECAR_FRONTIER_BITSET ||
                      sc.dtype == IMPULSE_SIDECAR_FRONTIER_U32 ||
                      sc.dtype == IMPULSE_SIDECAR_FRONTIER_U64)) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    uint64_t dom_card = 0u;
    uint64_t rel_edges = 0u;
    if (has_domain) {
        if (!lookup_snapshot_domain_card(snapshot, dom_id, &dom_card)) {
            return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
        }
    } else if (has_relation) {
        if (!lookup_snapshot_relation_edge_count(snapshot, dom_id, &rel_edges)) {
            return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
        }
    }

    const size_t elem_sz = dtype_elem_size(sc.dtype);
    if (elem_sz == 0u) return IMPULSE_VM_ERR_INVALID_OPERAND;

    if (sc.dtype == IMPULSE_SIDECAR_FRONTIER_BITSET) {
        if (!has_domain) {
            // Unbound bitset: infer count as 64 * word_count if multiple of 8
            if ((payload_bytes % 8u) != 0u) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            sc.count = static_cast<uint64_t>(payload_bytes / 8u) * 64ULL;
        } else {
            const size_t expected_words = (dom_card > 0u) ? static_cast<size_t>((dom_card + 63ULL) >> 6) : 0u;
            if (payload_bytes != expected_words * 8u) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            sc.count = dom_card;
        }
    } else if (sc.dtype == IMPULSE_SIDECAR_FRONTIER_U32 || sc.dtype == IMPULSE_SIDECAR_FRONTIER_U64) {
        if ((payload_bytes % elem_sz) != 0u) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        sc.count = static_cast<uint64_t>(payload_bytes / elem_sz);
    } else {
        // Dense numeric vector (F32/F64/I64/U64)
        if ((payload_bytes % elem_sz) != 0u) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        sc.count = static_cast<uint64_t>(payload_bytes / elem_sz);
        if (has_domain && sc.count != dom_card) {
            return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        }
        if (has_relation && sc.count != rel_edges) {
            return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        }
    }

    if (sc.count > static_cast<uint64_t>(UINT32_MAX)) {
        return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }

    // Ensure aligned data_ptr (zero-copy if mmap + aligned; fallback copy if unaligned .npy or u32 frontier)
    if (sc.dtype == IMPULSE_SIDECAR_FRONTIER_U32) {
        // Widen uint32_t IDs -> uint64_t[] so IMPULSE_VM_PARAM_FRONTIER_IDS consumes directly
        const size_t n = static_cast<size_t>(sc.count);
        if (!sc.owned_buf.alloc(n * sizeof(uint64_t), 64u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        auto* dst = static_cast<uint64_t*>(sc.owned_buf.ptr);
        for (size_t i = 0; i < n; ++i) {
            uint32_t id = 0u;
            std::memcpy(&id, raw_payload + i * 4u, 4u);
            if (has_domain && static_cast<uint64_t>(id) >= dom_card) {
                return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            }
            dst[i] = static_cast<uint64_t>(id);
        }
        sc.data_ptr = dst;
        sc.mmap_region.close(); // no longer needed
    } else {
        const bool strict_align_64_early = (opts.flags & IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64) != 0u;
        if (strict_align_64_early && is_mmap_backing && payload_bytes > 0u &&
            (reinterpret_cast<uintptr_t>(raw_payload) & 63u) != 0u) {
            return IMPULSE_VM_ERR_ALIGNMENT;
        }
        const size_t req_align = elem_sz; // 4 for F32, 8 for F64/I64/U64/BITSET/FRONTIER_U64
        const bool aligned = (payload_bytes == 0u) ||
                             ((reinterpret_cast<uintptr_t>(raw_payload) & (req_align - 1u)) == 0u);
        if (is_mmap_backing && aligned) {
            sc.data_ptr = (payload_bytes > 0u) ? static_cast<const void*>(raw_payload) : nullptr;
        } else if (!is_mmap_backing && aligned) {
            sc.data_ptr = (payload_bytes > 0u) ? static_cast<const void*>(raw_payload) : nullptr;
        } else {
            // Unaligned .npy payload fallback: copy into 64B-aligned owned buffer
            if (!sc.owned_buf.alloc(payload_bytes, 64u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            if (payload_bytes > 0u) std::memcpy(sc.owned_buf.ptr, raw_payload, payload_bytes);
            sc.data_ptr = sc.owned_buf.ptr;
            sc.mmap_region.close();
        }

        // Validate sparse u64 frontier IDs against domain_card
        if (sc.dtype == IMPULSE_SIDECAR_FRONTIER_U64 && has_domain && sc.count > 0u) {
            const auto* ids = static_cast<const uint64_t*>(sc.data_ptr);
            for (uint64_t i = 0; i < sc.count; ++i) {
                if (ids[i] >= dom_card) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            }
        }
        // Validate dense bitset tail padding bits are zero
        if (sc.dtype == IMPULSE_SIDECAR_FRONTIER_BITSET && has_domain && sc.count > 0u) {
            const size_t nw = static_cast<size_t>((sc.count + 63ULL) >> 6);
            if (!check_bitset_tail_zero(static_cast<const uint64_t*>(sc.data_ptr), sc.count, nw)) {
                return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            }
        }
    }

    // Load optional paired .valid.bits
    if (opts.valid_bits_path) {
        impulse_vm_status_t st = load_optional_valid_bits(opts.valid_bits_path, opts.io_mode, sc.count, sc);
        if (st != IMPULSE_VM_OK) return st;
    }

    // Enforce NAN_REJECT upfront on F32/F64 if requested
    const bool nan_reject = (opts.flags & IMPULSE_VM_PARAM_FLAG_NAN_REJECT) != 0u;
    if (nan_reject && sc.count > 0u) {
        if (sc.dtype == IMPULSE_SIDECAR_F32) {
            const auto* p = static_cast<const float*>(sc.data_ptr);
            for (uint64_t i = 0; i < sc.count; ++i) {
                if (std::isnan(p[i])) return IMPULSE_VM_ERR_INVALID_OPERAND;
            }
        } else if (sc.dtype == IMPULSE_SIDECAR_F64) {
            const auto* p = static_cast<const double*>(sc.data_ptr);
            for (uint64_t i = 0; i < sc.count; ++i) {
                if (std::isnan(p[i])) return IMPULSE_VM_ERR_INVALID_OPERAND;
            }
        }
    }

    // Enforce STRICT_ALIGN_64 if requested
    const bool strict_align_64 = (opts.flags & IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64) != 0u;
    if (strict_align_64 && sc.count > 0u && sc.data_ptr != nullptr &&
        (reinterpret_cast<uintptr_t>(sc.data_ptr) & 63u) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }

    sc.domain_id = dom_id;
    uint16_t bflags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY;
    if (has_domain && sc.dtype != IMPULSE_SIDECAR_FRONTIER_U32 && sc.dtype != IMPULSE_SIDECAR_FRONTIER_U64) {
        bflags |= IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND;
    } else if (has_relation) {
        bflags |= IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
    }
    if (strict_align_64) {
        bflags |= IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
    }
    if (nan_reject) {
        bflags |= IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
    } else if (sc.dtype == IMPULSE_SIDECAR_F32 || sc.dtype == IMPULSE_SIDECAR_F64) {
        bflags |= IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
    }
    sc.bind_flags = bflags;
    return IMPULSE_VM_OK;
}

impulse_sidecar_open_opts_t normalize_open_opts(const impulse_sidecar_open_opts_t* opts, bool* ok) noexcept {
    impulse_sidecar_open_opts_t out{};
    out.struct_size = sizeof(impulse_sidecar_open_opts_t);
    out.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    out.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
    out.domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND;
    out.reserved = 0u;
    out.valid_bits_path = nullptr;
    *ok = true;
    if (!opts) return out;
    if (opts->struct_size != sizeof(impulse_sidecar_open_opts_t)) {
        *ok = false;
        return out;
    }
    if (opts->io_mode != IMPULSE_SIDECAR_IO_MMAP && opts->io_mode != IMPULSE_SIDECAR_IO_READ) {
        *ok = false;
        return out;
    }
    out = *opts;
    return out;
}

} // namespace

extern "C" {

IMPULSE_API impulse_vm_status_t impulse_sidecar_open_raw(
    const char* path,
    impulse_sidecar_dtype_t dtype,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts_in,
    impulse_sidecar_t** out_sidecar
) {
    if (!out_sidecar) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_sidecar = nullptr;
    if (!path || path[0] == '\0' || dtype_elem_size(dtype) == 0u) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    bool opts_ok = false;
    impulse_sidecar_open_opts_t opts = normalize_open_opts(opts_in, &opts_ok);
    if (!opts_ok) return IMPULSE_VM_ERR_INVALID_OPERAND;

    auto sc = std::make_unique<impulse_sidecar>();
    sc->dtype = dtype;

    const uint8_t* raw = nullptr;
    size_t file_size = 0u;
    bool is_mmap = (opts.io_mode == IMPULSE_SIDECAR_IO_MMAP);
    if (is_mmap) {
        impulse_vm_status_t st = sc->mmap_region.open_readonly(path);
        if (st != IMPULSE_VM_OK) return st;
        raw = static_cast<const uint8_t*>(sc->mmap_region.ptr);
        file_size = sc->mmap_region.size;
    } else {
        impulse_vm_status_t st = read_file_bulk(path, sc->owned_buf);
        if (st != IMPULSE_VM_OK) return st;
        raw = static_cast<const uint8_t*>(sc->owned_buf.ptr);
        file_size = sc->owned_buf.size;
    }

    impulse_vm_status_t st = validate_and_finalize_sidecar(snapshot, opts, raw, file_size, is_mmap, *sc);
    if (st != IMPULSE_VM_OK) return st;

    *out_sidecar = sc.release();
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_sidecar_open_raw_range(
    const char* path,
    uint64_t byte_offset,
    uint64_t byte_len,
    impulse_sidecar_dtype_t dtype,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts_in,
    impulse_sidecar_t** out_sidecar
) {
    if (!out_sidecar) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_sidecar = nullptr;
    if (!path || path[0] == '\0' || dtype_elem_size(dtype) == 0u) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    bool opts_ok = false;
    impulse_sidecar_open_opts_t opts = normalize_open_opts(opts_in, &opts_ok);
    if (!opts_ok) return IMPULSE_VM_ERR_INVALID_OPERAND;

    auto sc = std::make_unique<impulse_sidecar>();
    sc->dtype = dtype;

    const uint8_t* raw = nullptr;
    size_t slice_bytes = 0u;
    bool is_mmap = (opts.io_mode == IMPULSE_SIDECAR_IO_MMAP);
    if (is_mmap) {
        impulse_vm_status_t st = sc->mmap_region.open_readonly(path);
        if (st != IMPULSE_VM_OK) return st;
        if (byte_offset > sc->mmap_region.size) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        const size_t avail = sc->mmap_region.size - static_cast<size_t>(byte_offset);
        const size_t want = (byte_len == 0ULL) ? avail : static_cast<size_t>(byte_len);
        if (want > avail) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        raw = (want > 0u) ? (static_cast<const uint8_t*>(sc->mmap_region.ptr) + byte_offset) : nullptr;
        slice_bytes = want;
    } else {
        impulse_vm_status_t st = read_file_range_bulk(path, byte_offset, byte_len, sc->owned_buf);
        if (st != IMPULSE_VM_OK) return st;
        raw = static_cast<const uint8_t*>(sc->owned_buf.ptr);
        slice_bytes = sc->owned_buf.size;
    }

    impulse_vm_status_t st = validate_and_finalize_sidecar(snapshot, opts, raw, slice_bytes, is_mmap, *sc);
    if (st != IMPULSE_VM_OK) return st;

    *out_sidecar = sc.release();
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_sidecar_from_slice(
    const impulse_slice_view_t* slice,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts_in,
    impulse_sidecar_t** out_sidecar
) {
    if (!out_sidecar) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_sidecar = nullptr;
    if (!slice || slice->struct_size != sizeof(impulse_slice_view_t)) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    impulse_sidecar_dtype_t dtype = static_cast<impulse_sidecar_dtype_t>(slice->dtype);
    const size_t elem_sz = dtype_elem_size(dtype);
    if (elem_sz == 0u) return IMPULSE_VM_ERR_INVALID_OPERAND;
    if (slice->count > 0ULL && slice->data_ptr == nullptr) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    bool opts_ok = false;
    impulse_sidecar_open_opts_t opts = normalize_open_opts(opts_in, &opts_ok);
    if (!opts_ok) return IMPULSE_VM_ERR_INVALID_OPERAND;

    // Explicit pointer alignment contract for zero-copy caller slices
    const size_t req_align = ((opts.flags & IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64) != 0u) ? 64u : elem_sz;
    if (slice->count > 0ULL && (reinterpret_cast<uintptr_t>(slice->data_ptr) & (req_align - 1u)) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }
    if (slice->valid_bits_ptr != nullptr && (reinterpret_cast<uintptr_t>(slice->valid_bits_ptr) & 7u) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }

    size_t payload_bytes = 0u;
    if (dtype == IMPULSE_SIDECAR_FRONTIER_BITSET) {
        payload_bytes = (slice->count > 0ULL) ? static_cast<size_t>(((slice->count + 63ULL) >> 6) * 8ULL) : 0u;
    } else {
        if (slice->count > (static_cast<uint64_t>(SIZE_MAX) / elem_sz)) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        payload_bytes = static_cast<size_t>(slice->count) * elem_sz;
    }

    auto sc = std::make_unique<impulse_sidecar>();
    sc->dtype = dtype;
    impulse_vm_status_t st = validate_and_finalize_sidecar(
        snapshot, opts, static_cast<const uint8_t*>(slice->data_ptr), payload_bytes, true, *sc);
    if (st != IMPULSE_VM_OK) return st;

    if (dtype == IMPULSE_SIDECAR_FRONTIER_BITSET &&
        (snapshot == nullptr || opts.domain_id == IMPULSE_SIDECAR_DOMAIN_UNBOUND)) {
        sc->count = slice->count;
        if (sc->count > 0ULL && sc->data_ptr != nullptr) {
            const size_t nw = static_cast<size_t>((sc->count + 63ULL) >> 6);
            if (!check_bitset_tail_zero(static_cast<const uint64_t*>(sc->data_ptr), sc->count, nw)) {
                return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            }
        }
    }

    if (slice->valid_bits_ptr != nullptr && sc->valid_bits == nullptr) {
        sc->valid_bits = slice->valid_bits_ptr;
    }
    *out_sidecar = sc.release();
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_sidecar_open_npy(
    const char* path,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts_in,
    impulse_sidecar_t** out_sidecar
) {
    if (!out_sidecar) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_sidecar = nullptr;
    if (!path || path[0] == '\0') return IMPULSE_VM_ERR_INVALID_OPERAND;

    bool opts_ok = false;
    impulse_sidecar_open_opts_t opts = normalize_open_opts(opts_in, &opts_ok);
    if (!opts_ok) return IMPULSE_VM_ERR_INVALID_OPERAND;

    auto sc = std::make_unique<impulse_sidecar>();
    const uint8_t* raw = nullptr;
    size_t file_size = 0u;
    bool is_mmap = (opts.io_mode == IMPULSE_SIDECAR_IO_MMAP);
    if (is_mmap) {
        impulse_vm_status_t st = sc->mmap_region.open_readonly(path);
        if (st != IMPULSE_VM_OK) return st;
        raw = static_cast<const uint8_t*>(sc->mmap_region.ptr);
        file_size = sc->mmap_region.size;
    } else {
        impulse_vm_status_t st = read_file_bulk(path, sc->owned_buf);
        if (st != IMPULSE_VM_OK) return st;
        raw = static_cast<const uint8_t*>(sc->owned_buf.ptr);
        file_size = sc->owned_buf.size;
    }

    NpyHeaderInfo hdr{};
    impulse_vm_status_t hst = parse_npy_header(raw, file_size, hdr);
    if (hst != IMPULSE_VM_OK) return hst;

    sc->dtype = hdr.dtype;
    const uint8_t* payload = raw + hdr.data_offset;
    const size_t payload_bytes = file_size - hdr.data_offset;

    impulse_vm_status_t st = validate_and_finalize_sidecar(snapshot, opts, payload, payload_bytes, is_mmap, *sc);
    if (st != IMPULSE_VM_OK) return st;

    *out_sidecar = sc.release();
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_sidecar_as_binding(
    const impulse_sidecar_t* sidecar,
    uint32_t param_id,
    impulse_vm_param_binding_t* out_binding
) {
    if (!sidecar || !out_binding) return IMPULSE_VM_ERR_INVALID_OPERAND;
    std::memset(out_binding, 0, sizeof(*out_binding));
    out_binding->param_id = param_id;
    out_binding->domain_id = (sidecar->domain_id == IMPULSE_SIDECAR_DOMAIN_UNBOUND) ? 0u : sidecar->domain_id;
    out_binding->flags = sidecar->bind_flags;
    out_binding->count = static_cast<uint32_t>(sidecar->count);
    out_binding->data_ptr = sidecar->data_ptr;
    out_binding->valid_bits = sidecar->valid_bits;

    switch (sidecar->dtype) {
        case IMPULSE_SIDECAR_F32:             out_binding->kind = IMPULSE_VM_PARAM_VEC_F32; break;
        case IMPULSE_SIDECAR_F64:             out_binding->kind = IMPULSE_VM_PARAM_VEC_F64; break;
        case IMPULSE_SIDECAR_I64:             out_binding->kind = IMPULSE_VM_PARAM_VEC_I64; break;
        case IMPULSE_SIDECAR_U64:             out_binding->kind = IMPULSE_VM_PARAM_VEC_U64; break;
        case IMPULSE_SIDECAR_FRONTIER_BITSET: out_binding->kind = IMPULSE_VM_PARAM_FRONTIER_BITSET; break;
        case IMPULSE_SIDECAR_FRONTIER_U32:
        case IMPULSE_SIDECAR_FRONTIER_U64:    out_binding->kind = IMPULSE_VM_PARAM_FRONTIER_IDS; break;
        default:                              return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_sidecar_dtype_t impulse_sidecar_dtype(const impulse_sidecar_t* sidecar) {
    return sidecar ? sidecar->dtype : IMPULSE_SIDECAR_DTYPE_AUTO;
}

IMPULSE_API uint64_t impulse_sidecar_count(const impulse_sidecar_t* sidecar) {
    return sidecar ? sidecar->count : 0ULL;
}

IMPULSE_API const void* impulse_sidecar_data(const impulse_sidecar_t* sidecar) {
    return sidecar ? sidecar->data_ptr : nullptr;
}

IMPULSE_API void impulse_sidecar_close(impulse_sidecar_t* sidecar) {
    if (!sidecar) return;
    if (sidecar->refcount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        delete sidecar;
    }
}

IMPULSE_API impulse_vm_status_t impulse_vm_export_output_vec(
    const impulse_vm_workspace_t* ws,
    uint32_t output_index,
    const char* path,
    const impulse_sidecar_export_opts_t* opts_in
) {
    if (!ws || !path || path[0] == '\0' || output_index >= ws->output_count) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    impulse_sidecar_export_opts_t opts{};
    opts.struct_size = sizeof(opts);
    opts.format = IMPULSE_SIDECAR_FMT_RAW;
    opts.target_dtype = IMPULSE_SIDECAR_DTYPE_AUTO;
    opts.flags = 0u;
    opts.int_null_sentinel = 0;
    opts.valid_bits_path = nullptr;
    if (opts_in) {
        if (opts_in->struct_size != sizeof(opts)) return IMPULSE_VM_ERR_INVALID_OPERAND;
        opts = *opts_in;
    }
    if (opts.format != IMPULSE_SIDECAR_FMT_RAW && opts.format != IMPULSE_SIDECAR_FMT_NPY) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }

    const impulse::vm::VmVector* v = ws->outputs[output_index].vec;
    if (!v) return IMPULSE_VM_ERR_INVALID_OPERAND;

    const uint32_t n = v->length;
    impulse_sidecar_dtype_t target = static_cast<impulse_sidecar_dtype_t>(opts.target_dtype);

    // Resolve AUTO target dtype & validate compatibility
    if (v->elem_tag == impulse::vm::kVecTagF64) {
        if (target == IMPULSE_SIDECAR_DTYPE_AUTO) target = IMPULSE_SIDECAR_F64;
        if (target != IMPULSE_SIDECAR_F32 && target != IMPULSE_SIDECAR_F64) {
            return IMPULSE_VM_ERR_TYPE_MISMATCH;
        }
    } else if (v->elem_tag == impulse::vm::kVecTagI64) {
        if (target == IMPULSE_SIDECAR_DTYPE_AUTO) target = IMPULSE_SIDECAR_I64;
        if (target != IMPULSE_SIDECAR_I64) return IMPULSE_VM_ERR_TYPE_MISMATCH;
    } else if (v->elem_tag == impulse::vm::kVecTagU64) {
        if (target == IMPULSE_SIDECAR_DTYPE_AUTO) target = IMPULSE_SIDECAR_U64;
        if (target != IMPULSE_SIDECAR_U64) return IMPULSE_VM_ERR_TYPE_MISMATCH;
    } else if (v->elem_tag == impulse::vm::kVecTagBool3vl) {
        if (target == IMPULSE_SIDECAR_DTYPE_AUTO) target = IMPULSE_SIDECAR_FRONTIER_BITSET;
        if (target != IMPULSE_SIDECAR_FRONTIER_BITSET || opts.format != IMPULSE_SIDECAR_FMT_RAW) {
            return IMPULSE_VM_ERR_TYPE_MISMATCH;
        }
    } else {
        return IMPULSE_VM_ERR_TYPE_MISMATCH;
    }

    // Strict null check for I64/U64 if requested without paired valid_bits_path
    const bool strict_no_nulls = (opts.flags & IMPULSE_SIDECAR_EXPORT_STRICT_NO_NULLS) != 0u;
    if (strict_no_nulls && !opts.valid_bits_path &&
        (target == IMPULSE_SIDECAR_I64 || target == IMPULSE_SIDECAR_U64)) {
        for (uint32_t i = 0; i < n; ++i) {
            if (!v->is_valid_at(i)) return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
    }

    const bool atomic = (opts.flags & IMPULSE_SIDECAR_EXPORT_ATOMIC) != 0u;
    const std::string tmp_path = atomic ? make_temp_path(path) : std::string(path);
    std::FILE* fp = std::fopen(tmp_path.c_str(), "wb");
    if (!fp) return IMPULSE_VM_ERR_IO;

    if (opts.format == IMPULSE_SIDECAR_FMT_NPY) {
        const char* descr = (target == IMPULSE_SIDECAR_F32) ? "<f4"
                          : (target == IMPULSE_SIDECAR_F64) ? "<f8"
                          : (target == IMPULSE_SIDECAR_I64) ? "<i8" : "<u8";
        std::string hdr = build_npy_v1_header(descr, n);
        if (!write_all(fp, hdr.data(), hdr.size())) {
            std::fclose(fp);
            if (atomic) std::remove(tmp_path.c_str());
            return IMPULSE_VM_ERR_IO;
        }
    }

    // Stream payload in 64 KB chunks (zero O(N) heap copy!)
    constexpr size_t kOutChunkBytes = 64u * 1024u;
    if (target == IMPULSE_SIDECAR_F32) {
        float buf[kOutChunkBytes / sizeof(float)];
        constexpr uint32_t kBatch = static_cast<uint32_t>(kOutChunkBytes / sizeof(float));
        float qnan = 0.0f;
        std::memcpy(&qnan, &kQuietNanF32Bits, sizeof(float));
        uint32_t i = 0u;
        while (i < n) {
            uint32_t take = (n - i < kBatch) ? (n - i) : kBatch;
            for (uint32_t k = 0; k < take; ++k) {
                uint32_t idx = i + k;
                if (!v->is_valid_at(idx)) {
                    buf[k] = qnan;
                } else if (v->f32_ro_data != nullptr) {
                    buf[k] = v->f32_ro_data[idx];
                } else {
                    buf[k] = static_cast<float>(v->read_f64_at(idx));
                }
            }
            if (!write_all(fp, buf, static_cast<size_t>(take) * sizeof(float))) {
                std::fclose(fp);
                if (atomic) std::remove(tmp_path.c_str());
                return IMPULSE_VM_ERR_IO;
            }
            i += take;
        }
    } else if (target == IMPULSE_SIDECAR_F64) {
        double buf[kOutChunkBytes / sizeof(double)];
        constexpr uint32_t kBatch = static_cast<uint32_t>(kOutChunkBytes / sizeof(double));
        double qnan = 0.0;
        std::memcpy(&qnan, &kQuietNanF64Bits, sizeof(double));
        uint32_t i = 0u;
        while (i < n) {
            uint32_t take = (n - i < kBatch) ? (n - i) : kBatch;
            for (uint32_t k = 0; k < take; ++k) {
                uint32_t idx = i + k;
                buf[k] = v->is_valid_at(idx) ? v->read_f64_at(idx) : qnan;
            }
            if (!write_all(fp, buf, static_cast<size_t>(take) * sizeof(double))) {
                std::fclose(fp);
                if (atomic) std::remove(tmp_path.c_str());
                return IMPULSE_VM_ERR_IO;
            }
            i += take;
        }
    } else if (target == IMPULSE_SIDECAR_I64 || target == IMPULSE_SIDECAR_U64) {
        int64_t buf[kOutChunkBytes / sizeof(int64_t)];
        constexpr uint32_t kBatch = static_cast<uint32_t>(kOutChunkBytes / sizeof(int64_t));
        uint32_t i = 0u;
        while (i < n) {
            uint32_t take = (n - i < kBatch) ? (n - i) : kBatch;
            for (uint32_t k = 0; k < take; ++k) {
                uint32_t idx = i + k;
                buf[k] = v->is_valid_at(idx) ? v->read_i64_at(idx) : opts.int_null_sentinel;
            }
            if (!write_all(fp, buf, static_cast<size_t>(take) * sizeof(int64_t))) {
                std::fclose(fp);
                if (atomic) std::remove(tmp_path.c_str());
                return IMPULSE_VM_ERR_IO;
            }
            i += take;
        }
    } else if (target == IMPULSE_SIDECAR_FRONTIER_BITSET) {
        const size_t nw = (n > 0u) ? ((static_cast<size_t>(n) + 63u) >> 6) : 0u;
        uint64_t buf[kOutChunkBytes / sizeof(uint64_t)];
        constexpr size_t kBatch = kOutChunkBytes / sizeof(uint64_t);
        size_t wi = 0u;
        while (wi < nw) {
            size_t take = (nw - wi < kBatch) ? (nw - wi) : kBatch;
            for (size_t k = 0; k < take; ++k) {
                size_t widx = wi + k;
                uint64_t word = v->bool_data_bits ? v->bool_data_bits[widx] : 0ULL;
                if (v->valid_bits) word &= v->valid_bits[widx];
                if (widx + 1u == nw && (n & 63u) != 0u) {
                    word &= ((1ULL << (n & 63u)) - 1ULL);
                }
                buf[k] = word;
            }
            if (!write_all(fp, buf, take * sizeof(uint64_t))) {
                std::fclose(fp);
                if (atomic) std::remove(tmp_path.c_str());
                return IMPULSE_VM_ERR_IO;
            }
            wi += take;
        }
    }

    impulse_vm_status_t st = finalize_output_file(fp, path, tmp_path, atomic);
    if (st != IMPULSE_VM_OK) return st;

    // Optional paired .valid.bits file
    if (opts.valid_bits_path && opts.valid_bits_path[0] != '\0') {
        const std::string vtmp = atomic ? make_temp_path(opts.valid_bits_path) : std::string(opts.valid_bits_path);
        std::FILE* vfp = std::fopen(vtmp.c_str(), "wb");
        if (!vfp) return IMPULSE_VM_ERR_IO;
        const size_t nw = (n > 0u) ? ((static_cast<size_t>(n) + 63u) >> 6) : 0u;
        uint64_t wbuf[1024];
        size_t wi = 0u;
        while (wi < nw) {
            size_t take = (nw - wi < 1024u) ? (nw - wi) : 1024u;
            for (size_t k = 0; k < take; ++k) {
                size_t widx = wi + k;
                uint64_t word = 0ULL;
                uint32_t base = static_cast<uint32_t>(widx << 6);
                uint32_t lim = (n - base < 64u) ? (n - base) : 64u;
                for (uint32_t b = 0; b < lim; ++b) {
                    if (v->is_valid_at(base + b)) word |= (1ULL << b);
                }
                wbuf[k] = word;
            }
            if (!write_all(vfp, wbuf, take * sizeof(uint64_t))) {
                std::fclose(vfp);
                if (atomic) std::remove(vtmp.c_str());
                return IMPULSE_VM_ERR_IO;
            }
            wi += take;
        }
        st = finalize_output_file(vfp, opts.valid_bits_path, vtmp, atomic);
        if (st != IMPULSE_VM_OK) return st;
    }

    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_vm_export_frontier(
    const impulse_vm_workspace_t* ws,
    uint8_t f_reg,
    const char* path,
    const impulse_sidecar_export_opts_t* opts_in
) {
    if (!ws || f_reg >= 16u || !path || path[0] == '\0') {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (!ws->is_f_init(f_reg)) return IMPULSE_VM_ERR_TYPE_MISMATCH;
    const auto& f = ws->f_regs[f_reg];
    if (f.multi_lane) return IMPULSE_VM_ERR_TYPE_MISMATCH;

    impulse_sidecar_export_opts_t opts{};
    opts.struct_size = sizeof(opts);
    opts.format = IMPULSE_SIDECAR_FMT_RAW;
    opts.target_dtype = IMPULSE_SIDECAR_FRONTIER_BITSET;
    opts.flags = 0u;
    if (opts_in) {
        if (opts_in->struct_size != sizeof(opts)) return IMPULSE_VM_ERR_INVALID_OPERAND;
        opts = *opts_in;
    }
    impulse_sidecar_dtype_t target = static_cast<impulse_sidecar_dtype_t>(opts.target_dtype);
    if (target == IMPULSE_SIDECAR_DTYPE_AUTO) {
        target = (opts.format == IMPULSE_SIDECAR_FMT_NPY)
                     ? IMPULSE_SIDECAR_FRONTIER_U64
                     : IMPULSE_SIDECAR_FRONTIER_BITSET;
    }
    if (target == IMPULSE_SIDECAR_FRONTIER_BITSET && opts.format != IMPULSE_SIDECAR_FMT_RAW) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (target != IMPULSE_SIDECAR_FRONTIER_BITSET &&
        target != IMPULSE_SIDECAR_FRONTIER_U32 &&
        target != IMPULSE_SIDECAR_FRONTIER_U64) {
        return IMPULSE_VM_ERR_TYPE_MISMATCH;
    }

    const bool atomic = (opts.flags & IMPULSE_SIDECAR_EXPORT_ATOMIC) != 0u;
    const std::string tmp_path = atomic ? make_temp_path(path) : std::string(path);
    std::FILE* fp = std::fopen(tmp_path.c_str(), "wb");
    if (!fp) return IMPULSE_VM_ERR_IO;

    if (target == IMPULSE_SIDECAR_FRONTIER_BITSET) {
        const uint64_t n = f.domain_card;
        const size_t nw = (n > 0u) ? static_cast<size_t>((n + 63ULL) >> 6) : 0u;
        const uint64_t last_mask = ((n & 63ULL) != 0ULL) ? ((1ULL << (n & 63ULL)) - 1ULL) : ~0ULL;

        if (f.tier == impulse::vm::kTierAllSpan) {
            uint64_t buf[1024];
            size_t wi = 0u;
            while (wi < nw) {
                size_t take = (nw - wi < 1024u) ? (nw - wi) : 1024u;
                for (size_t k = 0; k < take; ++k) {
                    buf[k] = (wi + k + 1u == nw) ? last_mask : ~0ULL;
                }
                if (!write_all(fp, buf, take * sizeof(uint64_t))) {
                    std::fclose(fp);
                    if (atomic) std::remove(tmp_path.c_str());
                    return IMPULSE_VM_ERR_IO;
                }
                wi += take;
            }
        } else if (f.dense_bits != nullptr && f.dense_words == nw) {
            // Stream directly from dense_bits, masking tail word cleanly
            if (nw > 1u && !write_all(fp, f.dense_bits, (nw - 1u) * sizeof(uint64_t))) {
                std::fclose(fp);
                if (atomic) std::remove(tmp_path.c_str());
                return IMPULSE_VM_ERR_IO;
            }
            if (nw > 0u) {
                uint64_t last_w = f.dense_bits[nw - 1u] & last_mask;
                if (!write_all(fp, &last_w, sizeof(uint64_t))) {
                    std::fclose(fp);
                    if (atomic) std::remove(tmp_path.c_str());
                    return IMPULSE_VM_ERR_IO;
                }
            }
        } else {
            // Sparse sorted IDs -> chunked bitset words (O(1) RAM!)
            uint64_t buf[1024];
            uint32_t id_pos = 0u;
            size_t wi = 0u;
            while (wi < nw) {
                size_t take = (nw - wi < 1024u) ? (nw - wi) : 1024u;
                std::memset(buf, 0, take * sizeof(uint64_t));
                const uint64_t win_end = static_cast<uint64_t>(wi + take) << 6;
                while (f.nodes && id_pos < f.node_count && f.nodes[id_pos] < win_end) {
                    uint32_t u = f.nodes[id_pos++];
                    size_t rel_w = static_cast<size_t>(u >> 6) - wi;
                    if (rel_w < take) buf[rel_w] |= (1ULL << (u & 63u));
                }
                if (wi + take == nw && take > 0u) {
                    buf[take - 1u] &= last_mask;
                }
                if (!write_all(fp, buf, take * sizeof(uint64_t))) {
                    std::fclose(fp);
                    if (atomic) std::remove(tmp_path.c_str());
                    return IMPULSE_VM_ERR_IO;
                }
                wi += take;
            }
        }
    } else {
        // Sparse IDs export (U32 or U64, raw or .npy)
        const uint64_t card = (f.tier == impulse::vm::kTierEmpty) ? 0ULL
                            : (f.tier == impulse::vm::kTierAllSpan) ? f.domain_card
                            : static_cast<uint64_t>(f.node_count);
        if (opts.format == IMPULSE_SIDECAR_FMT_NPY) {
            const char* descr = (target == IMPULSE_SIDECAR_FRONTIER_U32) ? "<u4" : "<u8";
            std::string hdr = build_npy_v1_header(descr, card);
            if (!write_all(fp, hdr.data(), hdr.size())) {
                std::fclose(fp);
                if (atomic) std::remove(tmp_path.c_str());
                return IMPULSE_VM_ERR_IO;
            }
        }

        auto flush_id = [&](uint32_t u) -> bool {
            if (target == IMPULSE_SIDECAR_FRONTIER_U32) {
                return write_all(fp, &u, sizeof(uint32_t));
            } else {
                uint64_t u64 = static_cast<uint64_t>(u);
                return write_all(fp, &u64, sizeof(uint64_t));
            }
        };

        bool ok = true;
        if (f.tier == impulse::vm::kTierAllSpan) {
            for (uint64_t u = 0; u < f.domain_card && ok; ++u) {
                ok = flush_id(static_cast<uint32_t>(u));
            }
        } else if (f.nodes != nullptr) {
            for (uint32_t i = 0; i < f.node_count && ok; ++i) {
                ok = flush_id(f.nodes[i]);
            }
        } else if (f.dense_bits != nullptr) {
            for (uint32_t wi = 0; wi < f.dense_words && ok; ++wi) {
                uint64_t word = f.dense_bits[wi];
                uint32_t base = wi << 6;
                while (word != 0ULL && ok) {
                    uint32_t b = static_cast<uint32_t>(std::countr_zero(word));
                    ok = flush_id(base + b);
                    word &= (word - 1ULL);
                }
            }
        }
        if (!ok) {
            std::fclose(fp);
            if (atomic) std::remove(tmp_path.c_str());
            return IMPULSE_VM_ERR_IO;
        }
    }

    return finalize_output_file(fp, path, tmp_path, atomic);
}

} // extern "C"

/* ============================================================================
 * Lifecycle-1 CompositeSnapshot Builder (P2 Attribute Overlays + P3 Virtual CSR)
 * ============================================================================ */

struct impulse_composite_builder {
    std::unique_ptr<impulse_snapshot> snap;
};

namespace {

uint8_t sidecar_dtype_to_imps_type_code(impulse_sidecar_dtype_t dt, bool nullable) noexcept {
    uint8_t base = 0u;
    switch (dt) {
        case IMPULSE_SIDECAR_I8:  base = 0x01u; break;
        case IMPULSE_SIDECAR_I16: base = 0x02u; break;
        case IMPULSE_SIDECAR_I32: base = 0x03u; break;
        case IMPULSE_SIDECAR_I64: base = 0x04u; break;
        case IMPULSE_SIDECAR_F32: base = 0x06u; break;
        case IMPULSE_SIDECAR_F64: base = 0x07u; break;
        case IMPULSE_SIDECAR_U8:  base = 0x11u; break;
        case IMPULSE_SIDECAR_U16: base = 0x12u; break;
        case IMPULSE_SIDECAR_U32: base = 0x13u; break;
        case IMPULSE_SIDECAR_U64: base = 0x14u; break;
        default: return 0u;
    }
    return nullable ? static_cast<uint8_t>(base | 0x80u) : base;
}

impulse_vm_status_t validate_overlay_slice(const impulse_slice_view_t* slice,
                                           uint64_t expected_count,
                                           uint32_t flags,
                                           impulse_external_attr_backing& out_backing) noexcept {
    if (!slice || slice->struct_size != sizeof(impulse_slice_view_t)) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    const auto dt = static_cast<impulse_sidecar_dtype_t>(slice->dtype);
    const uint8_t tc = sidecar_dtype_to_imps_type_code(dt, slice->valid_bits_ptr != nullptr);
    const size_t elem_sz = dtype_elem_size(dt);
    if (tc == 0u || elem_sz == 0u) return IMPULSE_VM_ERR_TYPE_MISMATCH;
    if (slice->count != expected_count) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    if (slice->count > static_cast<uint64_t>(UINT32_MAX)) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    if (slice->count > 0ULL && slice->data_ptr == nullptr) return IMPULSE_VM_ERR_INVALID_OPERAND;

    const bool strict64 = (flags & IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64) != 0u;
    const size_t req_align = strict64 ? 64u : elem_sz;
    if (slice->count > 0ULL && (reinterpret_cast<uintptr_t>(slice->data_ptr) & (req_align - 1u)) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }
    if (slice->valid_bits_ptr != nullptr && (reinterpret_cast<uintptr_t>(slice->valid_bits_ptr) & 7u) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }

    const bool nan_reject = (flags & IMPULSE_VM_PARAM_FLAG_NAN_REJECT) != 0u;
    if (nan_reject && slice->count > 0ULL) {
        if (dt == IMPULSE_SIDECAR_F32) {
            const auto* p = static_cast<const float*>(slice->data_ptr);
            for (uint64_t i = 0; i < slice->count; ++i) {
                if (std::isnan(p[i])) return IMPULSE_VM_ERR_INVALID_OPERAND;
            }
        } else if (dt == IMPULSE_SIDECAR_F64) {
            const auto* p = static_cast<const double*>(slice->data_ptr);
            for (uint64_t i = 0; i < slice->count; ++i) {
                if (std::isnan(p[i])) return IMPULSE_VM_ERR_INVALID_OPERAND;
            }
        }
    }

    out_backing.data_ptr = slice->data_ptr;
    out_backing.valid_bits = slice->valid_bits_ptr;
    out_backing.type_code = tc;
    out_backing.count = static_cast<uint32_t>(slice->count);
    out_backing.nan_as_null = !nan_reject;
    return IMPULSE_VM_OK;
}

bool find_domain_index_by_id(const impulse_snapshot& snap, uint16_t domain_id, size_t* out_idx, uint64_t* out_card) noexcept {
    for (size_t i = 0; i < snap.domains.size(); ++i) {
        if (snap.domains[i].domain_id == domain_id) {
            if (out_idx) *out_idx = i;
            if (out_card) *out_card = snap.domains[i].node_count;
            return true;
        }
    }
    return false;
}

uint64_t read_u_elem(const void* ptr, size_t width, uint64_t idx) noexcept {
    const auto* b = static_cast<const uint8_t*>(ptr);
    if (width == 2u) { uint16_t v = 0; std::memcpy(&v, b + idx * 2u, 2u); return v; }
    if (width == 4u) { uint32_t v = 0; std::memcpy(&v, b + idx * 4u, 4u); return v; }
    uint64_t v = 0; std::memcpy(&v, b + idx * 8u, 8u); return v;
}

} // namespace

extern "C" {

IMPULSE_API impulse_vm_status_t impulse_composite_builder_create(
    const impulse_snapshot_t* base_snapshot,
    impulse_composite_builder_t** out_builder
) {
    if (!out_builder) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_builder = nullptr;
    if (!base_snapshot) return IMPULSE_VM_ERR_NULL_SNAPSHOT;

    auto s = std::make_unique<impulse_snapshot>();
    {
        // Promote base_snapshot's raw mmap ownership to a shared refcounted owner so
        // closing base_snapshot before derived composite snapshots is 100% UAF-proof.
        std::lock_guard<std::mutex> lock(base_snapshot->vm_view_mutex);
        if (!base_snapshot->mmap_owner && base_snapshot->owns_mmap &&
            base_snapshot->mmap_ptr && base_snapshot->file_size > 0u) {
            base_snapshot->mmap_owner = std::make_shared<impulse_mmap_owner>(
                base_snapshot->mmap_ptr, base_snapshot->file_size);
            base_snapshot->owns_mmap = false;
        }
        s->mmap_owner = base_snapshot->mmap_owner;
    }
    s->mmap_ptr = base_snapshot->mmap_ptr;
    s->file_size = base_snapshot->file_size;
    s->owns_mmap = false;
    s->pinned_sidecars = base_snapshot->pinned_sidecars;
    s->header = base_snapshot->header;
    // Clear crypto_signed provenance bit (bit 6 / 0x40 in global_features) on derived composite views
    s->header.required_features &= ~0x40ULL;
    s->domains = base_snapshot->domains;
    s->domain_names = base_snapshot->domain_names;
    s->domain_attributes = base_snapshot->domain_attributes;
    s->domain_attribute_names = base_snapshot->domain_attribute_names;
    s->relations = base_snapshot->relations;
    s->relation_names = base_snapshot->relation_names;
    s->relation_virtual_components = base_snapshot->relation_virtual_components;
    s->relation_attributes = base_snapshot->relation_attributes;
    s->relation_attribute_names = base_snapshot->relation_attribute_names;
    s->indexes = base_snapshot->indexes;
    s->index_names = base_snapshot->index_names;
    s->metadata_entries = base_snapshot->metadata_entries;
    s->overlay_domain_attrs = base_snapshot->overlay_domain_attrs;
    s->overlay_edge_attrs = base_snapshot->overlay_edge_attrs;
    s->overlay_relations = base_snapshot->overlay_relations;

    auto b = std::make_unique<impulse_composite_builder>();
    b->snap = std::move(s);
    *out_builder = b.release();
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_composite_attach_domain_attr(
    impulse_composite_builder_t* builder,
    uint16_t domain_id,
    const char* attr_name,
    const impulse_slice_view_t* slice,
    uint32_t flags
) {
    if (!builder || !builder->snap || !attr_name || attr_name[0] == '\0') {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    auto& s = *builder->snap;
    size_t dom_idx = 0u;
    uint64_t dom_card = 0ULL;
    if (!find_domain_index_by_id(s, domain_id, &dom_idx, &dom_card)) {
        return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
    }
    impulse_external_attr_backing backing{};
    impulse_vm_status_t st = validate_overlay_slice(slice, dom_card, flags, backing);
    if (st != IMPULSE_VM_OK) return st;

    if (s.domain_attributes.size() <= dom_idx) s.domain_attributes.resize(dom_idx + 1u);
    if (s.domain_attribute_names.size() <= dom_idx) s.domain_attribute_names.resize(dom_idx + 1u);

    auto& descs = s.domain_attributes[dom_idx];
    auto& names = s.domain_attribute_names[dom_idx];
    size_t attr_idx = names.size();
    bool shadowed = false;
    for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == attr_name) {
            attr_idx = i;
            shadowed = true;
            break;
        }
    }

    impulse_attribute_descriptor_t desc{};
    desc.type_code = backing.type_code;
    desc.dimension = 1u;
    desc.data_bytes = static_cast<uint64_t>(backing.count) * dtype_elem_size(static_cast<impulse_sidecar_dtype_t>(slice->dtype));

    if (shadowed) {
        descs[attr_idx] = desc;
        // Hide stale .imps secondary indexes targeting this shadowed domain attribute
        for (size_t k = 0; k < s.indexes.size(); ) {
            if (s.indexes[k].domain_id == domain_id &&
                s.indexes[k].relation_id == 0xFFFFu &&
                s.indexes[k].attribute_index == static_cast<uint16_t>(attr_idx)) {
                s.indexes.erase(s.indexes.begin() + static_cast<ptrdiff_t>(k));
                if (k < s.index_names.size()) s.index_names.erase(s.index_names.begin() + static_cast<ptrdiff_t>(k));
            } else {
                ++k;
            }
        }
    } else {
        if (descs.size() >= UINT16_MAX) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        descs.push_back(desc);
        names.emplace_back(attr_name);
        s.domains[dom_idx].attr_count = static_cast<uint16_t>(descs.size());
    }

    const uint32_t key = (static_cast<uint32_t>(dom_idx) << 16) | static_cast<uint32_t>(attr_idx);
    s.overlay_domain_attrs[key] = backing;
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_composite_attach_edge_attr(
    impulse_composite_builder_t* builder,
    uint16_t relation_id,
    const char* attr_name,
    const impulse_slice_view_t* slice,
    uint32_t flags
) {
    if (!builder || !builder->snap || !attr_name || attr_name[0] == '\0') {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    auto& s = *builder->snap;
    if (relation_id >= s.relations.size()) {
        return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
    }
    const uint64_t edge_cnt = s.relations[relation_id].edge_count;
    impulse_external_attr_backing backing{};
    impulse_vm_status_t st = validate_overlay_slice(slice, edge_cnt, flags, backing);
    if (st != IMPULSE_VM_OK) return st;

    if (s.relation_attributes.size() <= relation_id) s.relation_attributes.resize(static_cast<size_t>(relation_id) + 1u);
    if (s.relation_attribute_names.size() <= relation_id) s.relation_attribute_names.resize(static_cast<size_t>(relation_id) + 1u);

    auto& descs = s.relation_attributes[relation_id];
    auto& names = s.relation_attribute_names[relation_id];
    size_t attr_idx = names.size();
    bool shadowed = false;
    for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == attr_name) {
            attr_idx = i;
            shadowed = true;
            break;
        }
    }

    impulse_attribute_descriptor_t desc{};
    desc.type_code = backing.type_code;
    desc.dimension = 1u;
    desc.data_bytes = static_cast<uint64_t>(backing.count) * dtype_elem_size(static_cast<impulse_sidecar_dtype_t>(slice->dtype));

    if (shadowed) {
        descs[attr_idx] = desc;
        for (size_t k = 0; k < s.indexes.size(); ) {
            if (s.indexes[k].relation_id == relation_id &&
                s.indexes[k].attribute_index == static_cast<uint16_t>(attr_idx)) {
                s.indexes.erase(s.indexes.begin() + static_cast<ptrdiff_t>(k));
                if (k < s.index_names.size()) s.index_names.erase(s.index_names.begin() + static_cast<ptrdiff_t>(k));
            } else {
                ++k;
            }
        }
    } else {
        if (descs.size() >= UINT16_MAX) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        descs.push_back(desc);
        names.emplace_back(attr_name);
        s.relations[relation_id].attr_count = static_cast<uint16_t>(descs.size());
    }

    const uint32_t key = (static_cast<uint32_t>(relation_id) << 16) | static_cast<uint32_t>(attr_idx);
    s.overlay_edge_attrs[key] = backing;
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_composite_attach_domain_sidecar(
    impulse_composite_builder_t* builder,
    uint16_t domain_id,
    const char* attr_name,
    const impulse_sidecar_t* sidecar
) {
    if (!sidecar) return IMPULSE_VM_ERR_INVALID_OPERAND;
    impulse_slice_view_t sv{};
    sv.struct_size = sizeof(sv);
    sv.dtype = static_cast<uint32_t>(sidecar->dtype);
    sv.count = sidecar->count;
    sv.data_ptr = sidecar->data_ptr;
    sv.valid_bits_ptr = sidecar->valid_bits;
    impulse_vm_status_t st = impulse_composite_attach_domain_attr(builder, domain_id, attr_name, &sv, sidecar->bind_flags);
    if (st == IMPULSE_VM_OK) {
        sidecar->refcount.fetch_add(1u, std::memory_order_relaxed);
        builder->snap->pinned_sidecars.emplace_back(
            const_cast<impulse_sidecar_t*>(sidecar),
            [](void* p) noexcept { impulse_sidecar_close(static_cast<impulse_sidecar_t*>(p)); });
    }
    return st;
}

IMPULSE_API impulse_vm_status_t impulse_composite_attach_edge_sidecar(
    impulse_composite_builder_t* builder,
    uint16_t relation_id,
    const char* attr_name,
    const impulse_sidecar_t* sidecar
) {
    if (!sidecar) return IMPULSE_VM_ERR_INVALID_OPERAND;
    impulse_slice_view_t sv{};
    sv.struct_size = sizeof(sv);
    sv.dtype = static_cast<uint32_t>(sidecar->dtype);
    sv.count = sidecar->count;
    sv.data_ptr = sidecar->data_ptr;
    sv.valid_bits_ptr = sidecar->valid_bits;
    impulse_vm_status_t st = impulse_composite_attach_edge_attr(builder, relation_id, attr_name, &sv, sidecar->bind_flags);
    if (st == IMPULSE_VM_OK) {
        sidecar->refcount.fetch_add(1u, std::memory_order_relaxed);
        builder->snap->pinned_sidecars.emplace_back(
            const_cast<impulse_sidecar_t*>(sidecar),
            [](void* p) noexcept { impulse_sidecar_close(static_cast<impulse_sidecar_t*>(p)); });
    }
    return st;
}

IMPULSE_API impulse_vm_status_t impulse_composite_attach_relation_csr(
    impulse_composite_builder_t* builder,
    const char* relation_name,
    uint16_t src_domain_id,
    uint16_t tgt_domain_id,
    const impulse_slice_view_t* csr_off,
    const impulse_slice_view_t* csr_col,
    const impulse_slice_view_t* csc_off,
    const impulse_slice_view_t* csc_col,
    const impulse_slice_view_t* csc_edge_ids,
    uint16_t* out_relation_id
) {
    if (!builder || !builder->snap || !relation_name || relation_name[0] == '\0' || !csr_off || !csr_col) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (csr_off->struct_size != sizeof(impulse_slice_view_t) || csr_col->struct_size != sizeof(impulse_slice_view_t)) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    auto& s = *builder->snap;
    if (s.relations.size() >= UINT16_MAX) {
        return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }
    for (const auto& existing : s.relation_names) {
        if (existing == relation_name) {
            return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
    }

    uint64_t src_card = 0ULL, tgt_card = 0ULL;
    if (!find_domain_index_by_id(s, src_domain_id, nullptr, &src_card) ||
        !find_domain_index_by_id(s, tgt_domain_id, nullptr, &tgt_card)) {
        return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
    }

    const auto off_dt = static_cast<impulse_sidecar_dtype_t>(csr_off->dtype);
    const uint8_t eidx_w = (off_dt == IMPULSE_SIDECAR_U32 || off_dt == IMPULSE_SIDECAR_FRONTIER_U32) ? 4u
                         : ((off_dt == IMPULSE_SIDECAR_U64 || off_dt == IMPULSE_SIDECAR_FRONTIER_U64) ? 8u : 0u);
    if (eidx_w == 0u) return IMPULSE_VM_ERR_TYPE_MISMATCH;
    if (csr_off->count != src_card + 1ULL || !csr_off->data_ptr) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    if ((reinterpret_cast<uintptr_t>(csr_off->data_ptr) & (eidx_w - 1u)) != 0u) return IMPULSE_VM_ERR_ALIGNMENT;

    const auto col_dt = static_cast<impulse_sidecar_dtype_t>(csr_col->dtype);
    const uint8_t nid_w = (col_dt == IMPULSE_SIDECAR_U16) ? 2u
                        : ((col_dt == IMPULSE_SIDECAR_U32 || col_dt == IMPULSE_SIDECAR_FRONTIER_U32) ? 4u
                        : ((col_dt == IMPULSE_SIDECAR_U64 || col_dt == IMPULSE_SIDECAR_FRONTIER_U64) ? 8u : 0u));
    if (nid_w == 0u) return IMPULSE_VM_ERR_TYPE_MISMATCH;
    const uint64_t edge_cnt = csr_col->count;
    if (edge_cnt > static_cast<uint64_t>(UINT32_MAX)) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    if (edge_cnt > 0ULL && !csr_col->data_ptr) return IMPULSE_VM_ERR_INVALID_OPERAND;
    if (edge_cnt > 0ULL && (reinterpret_cast<uintptr_t>(csr_col->data_ptr) & (nid_w - 1u)) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }

    // Mandatory upfront O(N_src + E) CSR monotonicity & target-ID bounds validation
    uint64_t prev = read_u_elem(csr_off->data_ptr, eidx_w, 0u);
    if (prev != 0ULL) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    for (uint64_t u = 1u; u <= src_card; ++u) {
        uint64_t cur = read_u_elem(csr_off->data_ptr, eidx_w, u);
        if (cur < prev || cur > edge_cnt) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        prev = cur;
    }
    if (prev != edge_cnt) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    for (uint64_t e = 0u; e < edge_cnt; ++e) {
        if (read_u_elem(csr_col->data_ptr, nid_w, e) >= tgt_card) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    }

    // Optional CSC validation
    const bool has_csc = (csc_off != nullptr || csc_col != nullptr);
    if (!has_csc && csc_edge_ids != nullptr) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (has_csc) {
        if (!csc_off || !csc_col ||
            csc_off->struct_size != sizeof(impulse_slice_view_t) ||
            csc_col->struct_size != sizeof(impulse_slice_view_t)) {
            return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
        if (csc_off->dtype != csr_off->dtype || csc_col->dtype != csr_col->dtype) {
            return IMPULSE_VM_ERR_TYPE_MISMATCH;
        }
        if (csc_off->count != tgt_card + 1ULL || csc_col->count != edge_cnt) {
            return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        }
        if (!csc_off->data_ptr || (edge_cnt > 0ULL && !csc_col->data_ptr)) return IMPULSE_VM_ERR_INVALID_OPERAND;
        if ((reinterpret_cast<uintptr_t>(csc_off->data_ptr) & (eidx_w - 1u)) != 0u) return IMPULSE_VM_ERR_ALIGNMENT;
        if (edge_cnt > 0ULL && (reinterpret_cast<uintptr_t>(csc_col->data_ptr) & (nid_w - 1u)) != 0u) return IMPULSE_VM_ERR_ALIGNMENT;

        uint64_t cprev = read_u_elem(csc_off->data_ptr, eidx_w, 0u);
        if (cprev != 0ULL) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        for (uint64_t v = 1u; v <= tgt_card; ++v) {
            uint64_t cur = read_u_elem(csc_off->data_ptr, eidx_w, v);
            if (cur < cprev || cur > edge_cnt) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            cprev = cur;
        }
        if (cprev != edge_cnt) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        for (uint64_t e = 0u; e < edge_cnt; ++e) {
            if (read_u_elem(csc_col->data_ptr, nid_w, e) >= src_card) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        }
        if (csc_edge_ids != nullptr) {
            if (csc_edge_ids->struct_size != sizeof(impulse_slice_view_t) || csc_edge_ids->dtype != csr_off->dtype) {
                return IMPULSE_VM_ERR_TYPE_MISMATCH;
            }
            if (csc_edge_ids->count != edge_cnt) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            if (edge_cnt > 0ULL && !csc_edge_ids->data_ptr) return IMPULSE_VM_ERR_INVALID_OPERAND;
            if (edge_cnt > 0ULL && (reinterpret_cast<uintptr_t>(csc_edge_ids->data_ptr) & (eidx_w - 1u)) != 0u) {
                return IMPULSE_VM_ERR_ALIGNMENT;
            }
            for (uint64_t e = 0u; e < edge_cnt; ++e) {
                if (read_u_elem(csc_edge_ids->data_ptr, eidx_w, e) >= edge_cnt) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            }
        }
    }

    const uint16_t rel_id = static_cast<uint16_t>(s.relations.size());
    impulse_relation_directory_entry_t rd{};
    rd.relation_id = rel_id;
    rd.src_domain_id = src_domain_id;
    rd.tgt_domain_id = tgt_domain_id;
    rd.node_id_width = nid_w;
    rd.edge_index_width = eidx_w;
    rd.node_count = src_card;
    rd.edge_count = edge_cnt;
    rd.csr_row_off_bytes = (src_card + 1ULL) * eidx_w;
    rd.csr_col_idx_bytes = edge_cnt * nid_w;
    if (has_csc) {
        rd.csc_row_off_bytes = (tgt_card + 1ULL) * eidx_w;
        rd.csc_col_idx_bytes = edge_cnt * nid_w;
    }

    s.relations.push_back(rd);
    s.relation_names.emplace_back(relation_name);
    s.relation_virtual_components.emplace_back();
    s.relation_attributes.emplace_back();
    s.relation_attribute_names.emplace_back();

    impulse_external_rel_backing rb{};
    rb.csr_off = static_cast<const uint8_t*>(csr_off->data_ptr);
    rb.csr_col = static_cast<const uint8_t*>(csr_col->data_ptr);
    rb.csc_off = has_csc ? static_cast<const uint8_t*>(csc_off->data_ptr) : nullptr;
    rb.csc_col = has_csc ? static_cast<const uint8_t*>(csc_col->data_ptr) : nullptr;
    rb.csc_eid = (has_csc && csc_edge_ids) ? static_cast<const uint8_t*>(csc_edge_ids->data_ptr) : nullptr;
    rb.node_id_width = nid_w;
    rb.edge_idx_width = eidx_w;
    rb.node_count = src_card;
    rb.edge_count = edge_cnt;
    s.overlay_relations[rel_id] = rb;

    if (out_relation_id) *out_relation_id = rel_id;
    return IMPULSE_VM_OK;
}

IMPULSE_API impulse_vm_status_t impulse_composite_build(
    impulse_composite_builder_t* builder,
    impulse_snapshot_t** out_composite
) {
    if (!out_composite) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_composite = nullptr;
    if (!builder || !builder->snap) return IMPULSE_VM_ERR_INVALID_OPERAND;
    *out_composite = builder->snap.release();
    return IMPULSE_VM_OK;
}

IMPULSE_API void impulse_composite_builder_destroy(impulse_composite_builder_t* builder) {
    delete builder;
}

} // extern "C"
