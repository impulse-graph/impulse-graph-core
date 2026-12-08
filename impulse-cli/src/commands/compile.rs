pub use crate::commands::external_sort::DomainKeyIndex;
use crate::commands::external_sort::{
    pad_row_offsets_file, write_streaming_domain_index, write_width_u64, EdgePair, EdgePayload,
    ExternalPairSorter, ExternalPayloadSorter, ModeBAttrSpec, ScratchDirGuard,
};
use crate::parquet_reader::{
    build_padded_validity_bitmap, parse_decimal64_spec, parse_type_code, read_parquet_column_data,
    read_text_column_data, NativeColumn,
};
use arrow_array::{
    Array, BooleanArray, Date32Array, Date64Array, Decimal128Array, Decimal64Array, Float16Array,
    Float32Array, Float64Array, Int16Array, Int32Array, Int64Array, Int8Array, LargeStringArray,
    RecordBatch, StringArray, TimestampMicrosecondArray, TimestampMillisecondArray,
    TimestampNanosecondArray, TimestampSecondArray, UInt16Array, UInt32Array, UInt64Array,
    UInt8Array,
};
use impulse_graph::spec::{
    KeyType, IMP_REL_CARDINALITY_1_1, IMP_REL_CARDINALITY_1_M, IMP_REL_CARDINALITY_M_1,
    IMP_REL_CARDINALITY_M_N,
};
use impulse_graph::{PayloadSource, SnapshotWriter, StreamingRelationFiles};
use parquet::arrow::arrow_reader::ParquetRecordBatchReaderBuilder;
use serde::Deserialize;
use std::collections::HashMap;
use std::error::Error;
use std::fs::{self, File};
use std::io::{self, BufRead, BufReader, BufWriter, Write};
use std::path::{Path, PathBuf};

const IO_BUF_CAPACITY: usize = 64 * 1024;
const STREAMING_EDGE_THRESHOLD: u64 = 500_000;

/// Build configuration for compiling a dataset manifest into a `.imps` binary snapshot.
#[derive(Debug, Clone)]
pub struct BuildOptions {
    pub embeddings: Vec<String>,
    pub vector_indices: Vec<String>,
    pub scratch_dir: Option<PathBuf>,
    pub memory_budget_mb: usize,
    /// Optional exact chunk byte limit override (used by tests to force external spills on small graphs).
    pub max_chunk_bytes_override: Option<usize>,
}

impl Default for BuildOptions {
    fn default() -> Self {
        Self {
            embeddings: Vec::new(),
            vector_indices: Vec::new(),
            scratch_dir: None,
            memory_budget_mb: 512,
            max_chunk_bytes_override: None,
        }
    }
}

impl BuildOptions {
    fn effective_chunk_bytes(&self) -> usize {
        if let Some(override_bytes) = self.max_chunk_bytes_override {
            return override_bytes.max(64);
        }
        let mb = self.memory_budget_mb.max(16);
        (mb / 2).max(8) * 1024 * 1024
    }
}

#[derive(Debug, Deserialize)]
struct Manifest {
    #[allow(dead_code)]
    version: Option<String>,
    domains: Vec<DomainDef>,
    relations: Vec<RelationDef>,
    embeddings: Option<Vec<String>>,
    vector_indices: Option<Vec<String>>,
    metadata: Option<HashMap<String, String>>,
}

#[derive(Debug, Deserialize)]
struct AttributeDef {
    name: String,
    column: String,
    #[serde(rename = "type")]
    type_name: Option<String>,
    dimension: Option<u32>,
}

#[derive(Debug, Deserialize)]
struct DomainDef {
    id: u16,
    name: String,
    key_type: String,
    dense_id_width: Option<u8>,
    file: Option<String>,
    format: Option<String>,
    id_column: Option<String>,
    key_attribute: Option<String>,
    attributes: Option<Vec<AttributeDef>>,
}

#[derive(Debug, Deserialize)]
struct RelationDef {
    name: Option<String>,
    src_domain: u16,
    tgt_domain: u16,
    encoding: Option<String>,
    cardinality: Option<String>,
    node_id_width: Option<u8>,
    edge_index_width: Option<u8>,
    virtual_components: Option<Vec<String>>,
    file: Option<String>,
    format: Option<String>,
    src_column: Option<String>,
    tgt_column: Option<String>,
    pub include_csr: Option<bool>,
    pub include_csc: Option<bool>,
    pub include_coo: Option<bool>,
    pub coo_order: Option<u8>,
    attributes: Option<Vec<AttributeDef>>,
}

fn parse_key_type(s: &str) -> KeyType {
    match s.trim().to_lowercase().as_str() {
        "int8" | "i8" => KeyType::Int8,
        "int16" | "i16" => KeyType::Int16,
        "int32" | "i32" | "int" | "integer" => KeyType::Int32,
        "int64" | "i64" | "long" => KeyType::Int64,
        "uint8" | "u8" => KeyType::Uint8,
        "uint16" | "u16" => KeyType::Uint16,
        "uint32" | "u32" => KeyType::Uint32,
        "uint64" | "u64" => KeyType::Uint64,
        "float32" | "f32" | "float" => KeyType::Float32,
        "float64" | "f64" | "double" => KeyType::Float64,
        "string" | "str" | "utf8" | "text" | "var_string" => KeyType::String,
        "uuid" | "uuid128" | "fixed_bytes" => KeyType::Uuid128,
        _ => KeyType::Int32,
    }
}

fn parse_cardinality_bits(s: &str) -> u64 {
    match s.trim().to_lowercase().as_str() {
        "m:1" | "m_1" | "many_to_one" => IMP_REL_CARDINALITY_M_1,
        "1:m" | "1_m" | "one_to_many" => IMP_REL_CARDINALITY_1_M,
        "1:1" | "1_1" | "one_to_one" => IMP_REL_CARDINALITY_1_1,
        _ => IMP_REL_CARDINALITY_M_N,
    }
}

fn parse_encoding_id(s: &str) -> u8 {
    match s.trim().to_lowercase().as_str() {
        "zstd" | "delta_vbyte" | "1" | "0x01" => 1,
        "raw_u16" | "u16" | "2" | "0x02" => 2,
        "coo" | "hybrid_16_32" | "3" | "0x03" => 3,
        _ => 0,
    }
}

fn is_parquet_file(file_path: &Path, format_opt: Option<&str>) -> bool {
    if let Some(fmt) = format_opt {
        if fmt.eq_ignore_ascii_case("parquet") || fmt.eq_ignore_ascii_case("pq") {
            return true;
        }
    }
    if let Some(ext) = file_path.extension() {
        let ext_str = ext.to_string_lossy().to_lowercase();
        return ext_str == "parquet" || ext_str == "pq";
    }
    false
}

fn base_type_element_size(base_type: u8, dimension: u32) -> usize {
    let base_size = match base_type {
        0x01 => 1,  // INT8
        0x02 => 2,  // INT16
        0x03 => 4,  // INT32
        0x04 => 8,  // INT64
        0x05 => 2,  // FLOAT16
        0x06 => 4,  // FLOAT32
        0x07 => 8,  // FLOAT64
        0x08 => 8,  // TIMESTAMP_MS
        0x09 => 8,  // TIMESTAMP_NS
        0x0A => 1,  // FIXED_BYTES
        0x0D => 8,  // INTERVAL_SEC_32 (u32 start_sec, u32 duration_sec)
        0x0E => 16, // INTERVAL_MS_64 (u64 start_ms, u64 duration_ms)
        0x11 => 1,  // UINT8
        0x12 => 2,  // UINT16
        0x13 => 4,  // UINT32
        0x14 => 8,  // UINT64
        0x15 => 8,  // DECIMAL64 (i64 unscaled)
        _ => 4,
    };
    base_size * (dimension.max(1) as usize)
}

fn reorder_native_column(col: &NativeColumn, permutation: &[usize]) -> NativeColumn {
    let is_nullable = (col.type_code & 0x80) != 0;
    let base_type = col.type_code & 0x7F;
    let old_count = col.row_count;
    let new_count = permutation.len();

    let (old_bitmap_words, raw_payload) = if is_nullable {
        let word_count = old_count.div_ceil(64);
        let raw_bitmap_bytes = word_count * 8;
        let padded_bitmap_bytes = if raw_bitmap_bytes == 0 {
            0
        } else {
            (raw_bitmap_bytes + 127) & !127
        };
        let words: Vec<u64> = col.data[..raw_bitmap_bytes]
            .as_chunks::<8>()
            .0
            .iter()
            .copied()
            .map(u64::from_le_bytes)
            .collect();
        (Some(words), &col.data[padded_bitmap_bytes..])
    } else {
        (None, &col.data[..])
    };

    let new_valid_flags: Vec<bool> = if let Some(ref words) = old_bitmap_words {
        permutation
            .iter()
            .map(|&orig| {
                if orig < old_count {
                    (words[orig / 64] & (1u64 << (orig % 64))) != 0
                } else {
                    false
                }
            })
            .collect()
    } else {
        vec![true; new_count]
    };

    let new_null_count = new_valid_flags.iter().filter(|&&v| !v).count();

    if base_type == 0x0B || base_type == 0x0C {
        let old_offsets = col.offsets.as_deref().unwrap_or(&[]);
        let mut new_offsets = vec![0u32];
        let mut new_payload = Vec::new();

        for &orig in permutation {
            if orig + 1 < old_offsets.len() {
                let start = old_offsets[orig] as usize;
                let end = old_offsets[orig + 1] as usize;
                if start <= end && end <= raw_payload.len() {
                    new_payload.extend_from_slice(&raw_payload[start..end]);
                }
            }
            new_offsets.push(new_payload.len() as u32);
        }

        let final_data = if is_nullable {
            let mut buf = build_padded_validity_bitmap(&new_valid_flags);
            buf.extend_from_slice(&new_payload);
            buf
        } else {
            new_payload
        };

        NativeColumn {
            name: col.name.clone(),
            type_code: col.type_code,
            dimension: col.dimension,
            precision: col.precision,
            scale: col.scale,
            data: final_data,
            offsets: Some(new_offsets),
            null_count: new_null_count,
            row_count: new_count,
        }
    } else {
        let elem_size = base_type_element_size(base_type, col.dimension);
        let mut new_payload = Vec::with_capacity(new_count * elem_size);
        let empty_elem = vec![0u8; elem_size];

        for &orig in permutation {
            let start = orig * elem_size;
            let end = start + elem_size;
            if end <= raw_payload.len() {
                new_payload.extend_from_slice(&raw_payload[start..end]);
            } else {
                new_payload.extend_from_slice(&empty_elem);
            }
        }

        let final_data = if is_nullable {
            let mut buf = build_padded_validity_bitmap(&new_valid_flags);
            buf.extend_from_slice(&new_payload);
            buf
        } else {
            new_payload
        };

        NativeColumn {
            name: col.name.clone(),
            type_code: col.type_code,
            dimension: col.dimension,
            precision: col.precision,
            scale: col.scale,
            data: final_data,
            offsets: None,
            null_count: new_null_count,
            row_count: new_count,
        }
    }
}

/// Detects delimiter and whether the first line is a header matching any expected column name.
fn detect_text_delimiter_and_headers(
    file_path: &Path,
    expected_cols: &[&str],
) -> Result<(u8, bool), Box<dyn Error>> {
    let file = File::open(file_path)?;
    let mut reader = BufReader::new(file);
    let mut first_line = String::new();
    reader.read_line(&mut first_line)?;

    let delimiter = if first_line.contains('\t') {
        b'\t'
    } else if first_line.contains(',') {
        b','
    } else {
        b' '
    };

    let has_headers = {
        let trimmed = first_line.trim();
        let tokens: Vec<&str> = if delimiter == b'\t' {
            trimmed.split('\t').collect()
        } else if delimiter == b',' {
            trimmed.split(',').collect()
        } else {
            trimmed.split_whitespace().collect()
        };
        expected_cols
            .iter()
            .any(|&col| tokens.iter().any(|t| t.trim() == col))
    };

    Ok((delimiter, has_headers))
}

/// Streams domain IDs from a text file (CSV/TSV/whitespace) directly into `DomainKeyIndex`
/// using a single reused line / `StringRecord` buffer (zero per-row heap allocations).
fn stream_text_domain_ids(
    file_path: &Path,
    id_col_name: &str,
    domain_idx: &mut DomainKeyIndex,
) -> Result<(), Box<dyn Error>> {
    let (delimiter, has_headers) = detect_text_delimiter_and_headers(file_path, &[id_col_name])?;

    if delimiter == b' ' && !has_headers {
        let file = File::open(file_path)?;
        let mut reader = BufReader::with_capacity(IO_BUF_CAPACITY, file);
        let mut line = String::new();
        loop {
            line.clear();
            let n = reader.read_line(&mut line)?;
            if n == 0 {
                break;
            }
            let trimmed = line.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            if let Some(first_tok) = trimmed.split_whitespace().next() {
                domain_idx.get_or_insert_str(first_tok);
            }
        }
    } else {
        let mut csv_reader = csv::ReaderBuilder::new()
            .delimiter(delimiter)
            .has_headers(has_headers)
            .flexible(true)
            .from_path(file_path)?;

        let target_idx = if has_headers {
            let headers = csv_reader.headers()?;
            headers
                .iter()
                .position(|h| h.trim() == id_col_name)
                .unwrap_or(0)
        } else {
            0
        };

        let mut record = csv::StringRecord::new();
        while csv_reader.read_record(&mut record)? {
            if let Some(val) = record.get(target_idx) {
                let trimmed = val.trim();
                if !trimmed.is_empty() {
                    domain_idx.get_or_insert_str(trimmed);
                }
            }
        }
    }
    Ok(())
}

/// Resolves element `i` of an Arrow ID array directly into `DomainKeyIndex` without allocating `String`s.
#[inline]
fn resolve_arrow_id(array: &dyn Array, i: usize, domain_idx: &mut DomainKeyIndex) -> u32 {
    if let Some(arr) = array.as_any().downcast_ref::<UInt64Array>() {
        domain_idx.get_or_insert_u64(arr.value(i))
    } else if let Some(arr) = array.as_any().downcast_ref::<UInt32Array>() {
        domain_idx.get_or_insert_u64(arr.value(i) as u64)
    } else if let Some(arr) = array.as_any().downcast_ref::<Int64Array>() {
        let v = arr.value(i);
        if v >= 0 {
            domain_idx.get_or_insert_u64(v as u64)
        } else {
            let s = v.to_string();
            domain_idx.get_or_insert_str(&s)
        }
    } else if let Some(arr) = array.as_any().downcast_ref::<Int32Array>() {
        let v = arr.value(i);
        if v >= 0 {
            domain_idx.get_or_insert_u64(v as u64)
        } else {
            let s = v.to_string();
            domain_idx.get_or_insert_str(&s)
        }
    } else if let Some(arr) = array.as_any().downcast_ref::<StringArray>() {
        domain_idx.get_or_insert_str(arr.value(i))
    } else if let Some(arr) = array.as_any().downcast_ref::<LargeStringArray>() {
        domain_idx.get_or_insert_str(arr.value(i))
    } else {
        domain_idx.get_or_insert_u64(i as u64)
    }
}

/// Streams domain IDs from a Parquet file `RecordBatch`-by-`RecordBatch` into `DomainKeyIndex`.
fn stream_parquet_domain_ids(
    file_path: &Path,
    id_col_name: &str,
    domain_idx: &mut DomainKeyIndex,
) -> Result<(), Box<dyn Error>> {
    let file = File::open(file_path)?;
    let builder = ParquetRecordBatchReaderBuilder::try_new(file)?;
    let reader = builder.build()?;

    for batch_res in reader {
        let batch = batch_res?;
        let schema = batch.schema();
        let col_idx = schema
            .index_of(id_col_name)
            .map_err(|_| format!("Parquet ID column '{}' not found in schema", id_col_name))?;
        let array = batch.column(col_idx);
        let len = array.len();
        for i in 0..len {
            resolve_arrow_id(array.as_ref(), i, domain_idx);
        }
    }
    Ok(())
}

enum EdgeAttrMode {
    /// Mode A: no edge attributes -> 8-byte `(src, tgt)`
    ModeA,
    /// Mode B: fixed-width non-nullable scalar edge attributes totaling <= 8 bytes -> 16-byte `(src, tgt, packed_u64)`
    ModeB(Vec<ModeBAttrSpec>),
    /// Mode C: general / nullable / string / vector / >8B edge attributes -> 16-byte `(src, tgt, orig_row)`
    ModeC,
}

fn classify_edge_attr_mode(r: &RelationDef) -> Result<EdgeAttrMode, Box<dyn Error>> {
    let attrs = match r.attributes {
        Some(ref a) if !a.is_empty() => a,
        _ => return Ok(EdgeAttrMode::ModeA),
    };

    let mut specs = Vec::with_capacity(attrs.len());
    let mut total_bytes: usize = 0;

    for attr in attrs {
        if attr.dimension.unwrap_or(1) != 1 {
            return Ok(EdgeAttrMode::ModeC);
        }
        let Some(ref type_str) = attr.type_name else {
            return Ok(EdgeAttrMode::ModeC);
        };
        let (precision, scale) = if let Some((_, p, s)) = parse_decimal64_spec(type_str)? {
            (p, s)
        } else {
            (0, 0)
        };
        let tc = parse_type_code(type_str);
        if (tc & 0x80) != 0 {
            // Nullable column -> Mode C (needs validity bitmap)
            return Ok(EdgeAttrMode::ModeC);
        }
        let width = match tc {
            0x01 | 0x11 => 1,
            0x02 | 0x05 | 0x12 => 2,
            0x03 | 0x06 | 0x13 => 4,
            0x04 | 0x07 | 0x08 | 0x09 | 0x14 | 0x15 => 8,
            _ => return Ok(EdgeAttrMode::ModeC),
        };
        if total_bytes + width > 8 {
            return Ok(EdgeAttrMode::ModeC);
        }
        specs.push(ModeBAttrSpec {
            name: attr.name.clone(),
            col_name: attr.column.clone(),
            type_code: tc,
            precision,
            scale,
            byte_offset: total_bytes,
            byte_width: width,
        });
        total_bytes += width;
    }

    Ok(EdgeAttrMode::ModeB(specs))
}

/// Extracts a single Mode B scalar attribute value at row `i` from a Parquet `RecordBatch` column.
fn extract_parquet_mode_b_cell(
    array: &dyn Array,
    i: usize,
    spec: &ModeBAttrSpec,
    out: &mut [u8],
) -> Result<bool, Box<dyn Error>> {
    if array.is_null(i) {
        out.fill(0);
        return Ok(true);
    }
    match spec.type_code {
        0x01 => {
            if let Some(a) = array.as_any().downcast_ref::<Int8Array>() {
                out[0] = a.value(i) as u8;
            } else if let Some(a) = array.as_any().downcast_ref::<UInt8Array>() {
                out[0] = a.value(i);
            } else if let Some(a) = array.as_any().downcast_ref::<BooleanArray>() {
                out[0] = a.value(i) as u8;
            } else {
                return Ok(false);
            }
        }
        0x02 => {
            if let Some(a) = array.as_any().downcast_ref::<Int16Array>() {
                out[0..2].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<UInt16Array>() {
                out[0..2].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x03 => {
            if let Some(a) = array.as_any().downcast_ref::<Int32Array>() {
                out[0..4].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<UInt32Array>() {
                out[0..4].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<Date32Array>() {
                out[0..4].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x04 => {
            if let Some(a) = array.as_any().downcast_ref::<Int64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<UInt64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<Date64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x05 => {
            if let Some(a) = array.as_any().downcast_ref::<Float16Array>() {
                out[0..2].copy_from_slice(&a.value(i).to_bits().to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x06 => {
            if let Some(a) = array.as_any().downcast_ref::<Float32Array>() {
                out[0..4].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x07 => {
            if let Some(a) = array.as_any().downcast_ref::<Float64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x08 => {
            if let Some(a) = array.as_any().downcast_ref::<TimestampMillisecondArray>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<TimestampSecondArray>() {
                out[0..8].copy_from_slice(&(a.value(i) * 1000).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<Int64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x09 => {
            if let Some(a) = array.as_any().downcast_ref::<TimestampNanosecondArray>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<TimestampMicrosecondArray>() {
                out[0..8].copy_from_slice(&(a.value(i) * 1000).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<Int64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x11 => {
            if let Some(a) = array.as_any().downcast_ref::<UInt8Array>() {
                out[0] = a.value(i);
            } else {
                return Ok(false);
            }
        }
        0x12 => {
            if let Some(a) = array.as_any().downcast_ref::<UInt16Array>() {
                out[0..2].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x13 => {
            if let Some(a) = array.as_any().downcast_ref::<UInt32Array>() {
                out[0..4].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x14 => {
            if let Some(a) = array.as_any().downcast_ref::<UInt64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        0x15 => {
            if let Some(a) = array.as_any().downcast_ref::<Decimal64Array>() {
                out[0..8].copy_from_slice(&a.value(i).to_le_bytes());
            } else if let Some(a) = array.as_any().downcast_ref::<Decimal128Array>() {
                let v = i64::try_from(a.value(i))
                    .map_err(|_| "Parquet DECIMAL128 value overflows i64")?;
                out[0..8].copy_from_slice(&v.to_le_bytes());
            } else {
                return Ok(false);
            }
        }
        _ => return Ok(false),
    }
    Ok(true)
}

enum EdgeSorter {
    ModeA(ExternalPairSorter),
    ModeB(ExternalPayloadSorter, Vec<ModeBAttrSpec>),
    ModeC(ExternalPayloadSorter),
}

impl EdgeSorter {
    fn has_spilled(&self) -> bool {
        match self {
            Self::ModeA(s) => s.has_spilled(),
            Self::ModeB(s, _) | Self::ModeC(s) => s.has_spilled(),
        }
    }

    fn total_count(&self) -> u64 {
        match self {
            Self::ModeA(s) => s.total_count(),
            Self::ModeB(s, _) | Self::ModeC(s) => s.total_count(),
        }
    }
}

/// Streams edges from a text file (CSV/TSV/whitespace) directly into an `EdgeSorter`,
/// resolving `(src, tgt)` via `DomainKeyIndex` on the fly with zero per-row heap allocations.
fn stream_text_edges_into_sorter(
    edge_file_path: &Path,
    r: &RelationDef,
    domain_node_maps: &mut HashMap<u16, DomainKeyIndex>,
    sorter: &mut EdgeSorter,
    scratch: &ScratchDirGuard,
) -> Result<(), Box<dyn Error>> {
    let src_col = r.src_column.as_deref().unwrap_or("src");
    let tgt_col = r.tgt_column.as_deref().unwrap_or("tgt");
    let (delimiter, has_headers) =
        detect_text_delimiter_and_headers(edge_file_path, &[src_col, tgt_col])?;

    let rel_label = r.name.as_deref().unwrap_or("<unnamed>");

    if delimiter == b' ' && !has_headers {
        let file = File::open(edge_file_path)?;
        let mut reader = BufReader::with_capacity(IO_BUF_CAPACITY, file);
        let mut line = String::new();
        let mut row_idx: u64 = 0;

        loop {
            line.clear();
            let n = reader.read_line(&mut line)?;
            if n == 0 {
                break;
            }
            let trimmed = line.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            let mut parts = trimmed.split_whitespace();
            let (Some(src_str), Some(tgt_str)) = (parts.next(), parts.next()) else {
                continue;
            };

            let src_idx = {
                let src_map = domain_node_maps.get_mut(&r.src_domain).ok_or_else(|| {
                    format!(
                        "Relation '{}' references undefined src_domain '{}'",
                        rel_label, r.src_domain
                    )
                })?;
                src_map.get_or_insert_str(src_str)
            };
            let tgt_idx = {
                let tgt_map = domain_node_maps.get_mut(&r.tgt_domain).ok_or_else(|| {
                    format!(
                        "Relation '{}' references undefined tgt_domain '{}'",
                        rel_label, r.tgt_domain
                    )
                })?;
                tgt_map.get_or_insert_str(tgt_str)
            };

            match sorter {
                EdgeSorter::ModeA(s) => {
                    s.push(
                        EdgePair {
                            src: src_idx,
                            tgt: tgt_idx,
                        },
                        scratch,
                    )?;
                }
                EdgeSorter::ModeB(s, specs) => {
                    let mut packed = [0u8; 8];
                    for spec in specs.iter() {
                        let tok = parts.next().unwrap_or("");
                        spec.parse_str_into(
                            tok,
                            &mut packed[spec.byte_offset..spec.byte_offset + spec.byte_width],
                        )?;
                    }
                    s.push(
                        EdgePayload {
                            src: src_idx,
                            tgt: tgt_idx,
                            payload: u64::from_le_bytes(packed),
                        },
                        scratch,
                    )?;
                }
                EdgeSorter::ModeC(s) => {
                    s.push(
                        EdgePayload {
                            src: src_idx,
                            tgt: tgt_idx,
                            payload: row_idx,
                        },
                        scratch,
                    )?;
                }
            }
            row_idx += 1;
        }
    } else {
        let mut csv_reader = csv::ReaderBuilder::new()
            .delimiter(delimiter)
            .has_headers(has_headers)
            .flexible(true)
            .from_path(edge_file_path)?;

        let (src_col_idx, tgt_col_idx, mode_b_col_indices): (usize, usize, Vec<Option<usize>>) =
            if has_headers {
                let headers = csv_reader.headers()?.clone();
                let s_i = headers
                    .iter()
                    .position(|h| h.trim() == src_col)
                    .unwrap_or(0);
                let t_i = headers
                    .iter()
                    .position(|h| h.trim() == tgt_col)
                    .unwrap_or(1);
                let mb_cols = if let EdgeSorter::ModeB(_, ref specs) = sorter {
                    specs
                        .iter()
                        .map(|sp| headers.iter().position(|h| h.trim() == sp.col_name))
                        .collect()
                } else {
                    Vec::new()
                };
                (s_i, t_i, mb_cols)
            } else {
                let mb_cols = if let EdgeSorter::ModeB(_, ref specs) = sorter {
                    (0..specs.len()).map(|i| Some(i + 2)).collect()
                } else {
                    Vec::new()
                };
                (0, 1, mb_cols)
            };

        let mut record = csv::StringRecord::new();
        let mut row_idx: u64 = 0;

        while csv_reader.read_record(&mut record)? {
            if src_col_idx >= record.len() || tgt_col_idx >= record.len() {
                continue;
            }
            let src_str = record[src_col_idx].trim();
            let tgt_str = record[tgt_col_idx].trim();

            let src_idx = {
                let src_map = domain_node_maps.get_mut(&r.src_domain).ok_or_else(|| {
                    format!(
                        "Relation '{}' references undefined src_domain '{}'",
                        rel_label, r.src_domain
                    )
                })?;
                src_map.get_or_insert_str(src_str)
            };
            let tgt_idx = {
                let tgt_map = domain_node_maps.get_mut(&r.tgt_domain).ok_or_else(|| {
                    format!(
                        "Relation '{}' references undefined tgt_domain '{}'",
                        rel_label, r.tgt_domain
                    )
                })?;
                tgt_map.get_or_insert_str(tgt_str)
            };

            match sorter {
                EdgeSorter::ModeA(s) => {
                    s.push(
                        EdgePair {
                            src: src_idx,
                            tgt: tgt_idx,
                        },
                        scratch,
                    )?;
                }
                EdgeSorter::ModeB(s, specs) => {
                    let mut packed = [0u8; 8];
                    for (spec, col_idx_opt) in specs.iter().zip(mode_b_col_indices.iter()) {
                        let raw = col_idx_opt.and_then(|ci| record.get(ci)).unwrap_or("");
                        spec.parse_str_into(
                            raw,
                            &mut packed[spec.byte_offset..spec.byte_offset + spec.byte_width],
                        )?;
                    }
                    s.push(
                        EdgePayload {
                            src: src_idx,
                            tgt: tgt_idx,
                            payload: u64::from_le_bytes(packed),
                        },
                        scratch,
                    )?;
                }
                EdgeSorter::ModeC(s) => {
                    s.push(
                        EdgePayload {
                            src: src_idx,
                            tgt: tgt_idx,
                            payload: row_idx,
                        },
                        scratch,
                    )?;
                }
            }
            row_idx += 1;
        }
    }

    Ok(())
}

/// Checks if a Parquet batch's columns can all be extracted in Mode B.
fn can_extract_parquet_mode_b(batch: &RecordBatch, specs: &[ModeBAttrSpec]) -> bool {
    let schema = batch.schema();
    for spec in specs {
        let Ok(col_idx) = schema.index_of(&spec.col_name) else {
            return false;
        };
        let arr = batch.column(col_idx);
        if arr.null_count() > 0 {
            return false;
        }
    }
    true
}

/// Streams edges from a Parquet file `RecordBatch`-by-`RecordBatch` into an `EdgeSorter`.
/// Returns `Ok(true)` if Mode B succeeded inline, or `Ok(false)` if Parquet fell back to Mode C.
fn stream_parquet_edges_into_sorter(
    edge_file_path: &Path,
    r: &RelationDef,
    domain_node_maps: &mut HashMap<u16, DomainKeyIndex>,
    sorter: &mut EdgeSorter,
    scratch: &ScratchDirGuard,
    chunk_bytes: usize,
) -> Result<(), Box<dyn Error>> {
    let src_col = r.src_column.as_deref().unwrap_or("src");
    let tgt_col = r.tgt_column.as_deref().unwrap_or("tgt");
    let rel_label = r.name.as_deref().unwrap_or("<unnamed>");

    // Check first batch if Mode B is active; if Parquet column types/nullability don't fit Mode B,
    // cleanly downgrade to Mode C before pushing anything.
    if let EdgeSorter::ModeB(_, ref specs) = sorter {
        let probe_file = File::open(edge_file_path)?;
        let probe_builder = ParquetRecordBatchReaderBuilder::try_new(probe_file)?;
        let mut probe_reader = probe_builder.build()?;
        let mut mode_b_ok = true;
        if let Some(first_batch_res) = probe_reader.next() {
            let batch = first_batch_res?;
            if !can_extract_parquet_mode_b(&batch, specs) {
                mode_b_ok = false;
            } else if batch.num_rows() > 0 {
                let schema = batch.schema();
                let mut probe_buf = [0u8; 8];
                for spec in specs {
                    let col_idx = schema.index_of(&spec.col_name)?;
                    let ok = extract_parquet_mode_b_cell(
                        batch.column(col_idx).as_ref(),
                        0,
                        spec,
                        &mut probe_buf[spec.byte_offset..spec.byte_offset + spec.byte_width],
                    )?;
                    if !ok {
                        mode_b_ok = false;
                        break;
                    }
                }
            }
        }
        if !mode_b_ok {
            *sorter = EdgeSorter::ModeC(ExternalPayloadSorter::new(chunk_bytes, "csr_c"));
        }
    }

    let file = File::open(edge_file_path)?;
    let builder = ParquetRecordBatchReaderBuilder::try_new(file)?;
    let reader = builder.build()?;

    let mut row_idx: u64 = 0;

    for batch_res in reader {
        let batch = batch_res?;
        let schema = batch.schema();
        let src_col_idx = schema
            .index_of(src_col)
            .map_err(|_| format!("Parquet ID column '{}' not found in schema", src_col))?;
        let tgt_col_idx = schema
            .index_of(tgt_col)
            .map_err(|_| format!("Parquet ID column '{}' not found in schema", tgt_col))?;

        let src_arr = batch.column(src_col_idx);
        let tgt_arr = batch.column(tgt_col_idx);
        if src_arr.len() != tgt_arr.len() {
            return Err(format!(
                "Relation '{}' Parquet column length mismatch: '{}' has {} rows, '{}' has {} rows",
                rel_label,
                src_col,
                src_arr.len(),
                tgt_col,
                tgt_arr.len()
            )
            .into());
        }

        let mode_b_col_indices: Vec<usize> = if let EdgeSorter::ModeB(_, ref specs) = sorter {
            specs
                .iter()
                .map(|sp| schema.index_of(&sp.col_name))
                .collect::<Result<Vec<_>, _>>()?
        } else {
            Vec::new()
        };

        let len = src_arr.len();
        for i in 0..len {
            let src_idx = {
                let src_map = domain_node_maps.get_mut(&r.src_domain).ok_or_else(|| {
                    format!(
                        "Relation '{}' references undefined src_domain '{}'",
                        rel_label, r.src_domain
                    )
                })?;
                resolve_arrow_id(src_arr.as_ref(), i, src_map)
            };
            let tgt_idx = {
                let tgt_map = domain_node_maps.get_mut(&r.tgt_domain).ok_or_else(|| {
                    format!(
                        "Relation '{}' references undefined tgt_domain '{}'",
                        rel_label, r.tgt_domain
                    )
                })?;
                resolve_arrow_id(tgt_arr.as_ref(), i, tgt_map)
            };

            match sorter {
                EdgeSorter::ModeA(s) => {
                    s.push(
                        EdgePair {
                            src: src_idx,
                            tgt: tgt_idx,
                        },
                        scratch,
                    )?;
                }
                EdgeSorter::ModeB(s, specs) => {
                    let mut packed = [0u8; 8];
                    for (spec, &ci) in specs.iter().zip(mode_b_col_indices.iter()) {
                        extract_parquet_mode_b_cell(
                            batch.column(ci).as_ref(),
                            i,
                            spec,
                            &mut packed[spec.byte_offset..spec.byte_offset + spec.byte_width],
                        )?;
                    }
                    s.push(
                        EdgePayload {
                            src: src_idx,
                            tgt: tgt_idx,
                            payload: u64::from_le_bytes(packed),
                        },
                        scratch,
                    )?;
                }
                EdgeSorter::ModeC(s) => {
                    s.push(
                        EdgePayload {
                            src: src_idx,
                            tgt: tgt_idx,
                            payload: row_idx,
                        },
                        scratch,
                    )?;
                }
            }
            row_idx += 1;
        }
    }

    Ok(())
}

struct StreamingAttrFile {
    name: String,
    type_code: u8,
    dimension: u32,
    precision: u16,
    scale: u8,
    path: PathBuf,
    byte_len: u64,
}

#[allow(clippy::large_enum_variant)]
enum CompiledRelation {
    InMemory {
        manifest_idx: usize,
        src_domain: u16,
        tgt_domain: u16,
        edges_count: u64,
        row_offsets: Vec<u32>,
        col_indices: Vec<u32>,
        attributes: Vec<NativeColumn>,
    },
    Streaming {
        manifest_idx: usize,
        src_domain: u16,
        tgt_domain: u16,
        edges_count: u64,
        node_w: u8,
        edge_w: u8,
        csr_row_off: Option<(PathBuf, u64)>, // (path, written_entries)
        csr_col_idx: Option<(PathBuf, u64)>, // (path, byte_len)
        csc_row_off: Option<(PathBuf, u64)>, // (path, written_entries)
        csc_col_idx: Option<(PathBuf, u64)>, // (path, byte_len)
        csc_edge_ids: Option<(PathBuf, u64)>, // (path, byte_len)
        coo_src: Option<(PathBuf, u64)>,     // (path, byte_len)
        coo_tgt: Option<(PathBuf, u64)>,     // (path, byte_len)
        streaming_attrs: Vec<StreamingAttrFile>,
        in_memory_attrs: Vec<NativeColumn>,
    },
}

pub fn run(manifest_path: &Path, output_path: &Path) -> Result<(), Box<dyn Error>> {
    run_with_build_options(manifest_path, output_path, &BuildOptions::default())
}

pub fn run_with_options(
    manifest_path: &Path,
    output_path: &Path,
    cli_embeddings: &[String],
    cli_vector_indices: &[String],
) -> Result<(), Box<dyn Error>> {
    run_with_build_options(
        manifest_path,
        output_path,
        &BuildOptions {
            embeddings: cli_embeddings.to_vec(),
            vector_indices: cli_vector_indices.to_vec(),
            ..Default::default()
        },
    )
}

pub fn run_with_build_options(
    manifest_path: &Path,
    output_path: &Path,
    opts: &BuildOptions,
) -> Result<(), Box<dyn Error>> {
    let is_stdout = output_path.to_str() == Some("-") || output_path.to_str() == Some("stdout");

    if !is_stdout {
        println!(
            "Compiling snapshot using manifest: {}...",
            manifest_path.display()
        );
    }

    let manifest_str = fs::read_to_string(manifest_path)?;
    let manifest: Manifest = serde_json::from_str(&manifest_str)?;
    let base_dir = manifest_path.parent().unwrap_or_else(|| Path::new("."));
    let chunk_bytes = opts.effective_chunk_bytes();

    // IMPORTANT: Declare `scratch` BEFORE `writer` so `writer` (and all PayloadSource temp files)
    // drops first, and `scratch` cleans up the directory afterward.
    let scratch = ScratchDirGuard::new(opts.scratch_dir.as_deref())?;
    let mut writer = SnapshotWriter::new(output_path.to_str().unwrap_or("snapshot.imps"));

    // Maps domain_id -> typed DomainKeyIndex (IdentityDense / Numeric / Strings)
    let mut domain_node_maps: HashMap<u16, DomainKeyIndex> = HashMap::new();
    for d in &manifest.domains {
        let kt = parse_key_type(&d.key_type);
        domain_node_maps.insert(d.id, DomainKeyIndex::new_for_key_type(kt));
    }

    // Process optional Domain files (streaming IDs + domain attributes)
    let mut compiled_domain_attributes: HashMap<u16, Vec<NativeColumn>> = HashMap::new();

    for d in &manifest.domains {
        if let Some(ref file_name) = d.file {
            let domain_file_path = base_dir.join(file_name);
            if !is_stdout {
                println!("  Reading domain file: {}...", domain_file_path.display());
            }

            let id_col = d.id_column.as_deref().unwrap_or("id");
            let dom_idx = domain_node_maps.get_mut(&d.id).unwrap();

            if is_parquet_file(&domain_file_path, d.format.as_deref()) {
                stream_parquet_domain_ids(&domain_file_path, id_col, dom_idx)?;

                if let Some(ref attrs) = d.attributes {
                    let reqs: Vec<(&str, Option<&str>, Option<u32>)> = attrs
                        .iter()
                        .map(|a| (a.column.as_str(), a.type_name.as_deref(), a.dimension))
                        .collect();
                    let cols = read_parquet_column_data(&domain_file_path, &reqs)?;
                    let mut domain_cols = Vec::new();
                    for attr in attrs {
                        if let Some(mut col) = cols.get(&attr.column).cloned() {
                            col.name = attr.name.clone();
                            domain_cols.push(col);
                        }
                    }
                    compiled_domain_attributes.insert(d.id, domain_cols);
                }
            } else {
                stream_text_domain_ids(&domain_file_path, id_col, dom_idx)?;

                if let Some(ref attrs) = d.attributes {
                    let reqs: Vec<(&str, Option<&str>, Option<u32>)> = attrs
                        .iter()
                        .map(|a| (a.column.as_str(), a.type_name.as_deref(), a.dimension))
                        .collect();
                    let cols = read_text_column_data(&domain_file_path, &reqs)?;
                    let mut domain_cols = Vec::new();
                    for attr in attrs {
                        if let Some(mut col) = cols.get(&attr.column).cloned() {
                            col.name = attr.name.clone();
                            domain_cols.push(col);
                        }
                    }
                    compiled_domain_attributes.insert(d.id, domain_cols);
                }
            }
        }
    }

    if let Some(ref meta) = manifest.metadata {
        if !meta.is_empty() {
            writer.set_metadata(meta.clone());
        }
    }

    // Validate relation uniqueness (keyed by endpoints, file, and explicit relation name)
    let mut seen_relations = std::collections::HashSet::new();
    for r in &manifest.relations {
        if !seen_relations.insert((r.src_domain, r.tgt_domain, &r.file, &r.name)) {
            return Err(format!(
                "Duplicate relation definition in manifest for src_domain {} -> tgt_domain {} (name: {:?}, file: {:?})",
                r.src_domain, r.tgt_domain, r.name, r.file
            )
            .into());
        }
    }

    let mut compiled_relations: Vec<CompiledRelation> = Vec::new();
    let mut deferred_virtual_relations: Vec<usize> = Vec::new();

    // Process Relations via streaming readers + out-of-core chunked merge-sort
    for (manifest_idx, r) in manifest.relations.iter().enumerate() {
        if r.virtual_components.is_some() {
            deferred_virtual_relations.push(manifest_idx);
            continue;
        }

        let mode = classify_edge_attr_mode(r)?;
        let mut sorter = match mode {
            EdgeAttrMode::ModeA => EdgeSorter::ModeA(ExternalPairSorter::new(chunk_bytes, "csr_a")),
            EdgeAttrMode::ModeB(specs) => {
                EdgeSorter::ModeB(ExternalPayloadSorter::new(chunk_bytes, "csr_b"), specs)
            }
            EdgeAttrMode::ModeC => {
                EdgeSorter::ModeC(ExternalPayloadSorter::new(chunk_bytes, "csr_c"))
            }
        };

        let mut is_parquet = false;
        let mut edge_file_path_opt: Option<PathBuf> = None;

        if let Some(ref rel_file) = r.file {
            let edge_file_path = base_dir.join(rel_file);
            if !is_stdout {
                println!("  Reading edge file: {}...", edge_file_path.display());
            }
            is_parquet = is_parquet_file(&edge_file_path, r.format.as_deref());

            if is_parquet {
                stream_parquet_edges_into_sorter(
                    &edge_file_path,
                    r,
                    &mut domain_node_maps,
                    &mut sorter,
                    &scratch,
                    chunk_bytes,
                )?;
            } else {
                stream_text_edges_into_sorter(
                    &edge_file_path,
                    r,
                    &mut domain_node_maps,
                    &mut sorter,
                    &scratch,
                )?;
            }
            edge_file_path_opt = Some(edge_file_path);
        }

        let edges_count = sorter.total_count();
        let spilled = sorter.has_spilled();

        // Check if src_domain exists
        let src_domain_count = domain_node_maps
            .get(&r.src_domain)
            .ok_or_else(|| {
                format!(
                    "Relation '{}' references undefined src_domain '{}'",
                    r.name.as_deref().unwrap_or("<unnamed>"),
                    r.src_domain
                )
            })?
            .len() as u32;

        let card_bits = r
            .cardinality
            .as_deref()
            .map(parse_cardinality_bits)
            .unwrap_or(0);
        let enc_id = r.encoding.as_deref().map(parse_encoding_id).unwrap_or(0);
        let want_flat_fwd = enc_id != 3
            && (card_bits == IMP_REL_CARDINALITY_M_1 || card_bits == IMP_REL_CARDINALITY_1_1);
        let want_flat_rev = enc_id != 3
            && (card_bits == IMP_REL_CARDINALITY_1_M || card_bits == IMP_REL_CARDINALITY_1_1);
        let is_flat = want_flat_fwd || want_flat_rev;

        let use_streaming = !is_flat
            && enc_id != 3
            && (spilled
                || edges_count >= STREAMING_EDGE_THRESHOLD
                || opts.max_chunk_bytes_override.is_some());

        // For Mode C, load raw edge attribute columns now (if any)
        let mut raw_attr_cols: HashMap<String, NativeColumn> = HashMap::new();
        if matches!(sorter, EdgeSorter::ModeC(_)) {
            if let (Some(ref edge_file_path), Some(ref attrs)) =
                (&edge_file_path_opt, &r.attributes)
            {
                let reqs: Vec<(&str, Option<&str>, Option<u32>)> = attrs
                    .iter()
                    .map(|a| (a.column.as_str(), a.type_name.as_deref(), a.dimension))
                    .collect();
                raw_attr_cols = if is_parquet {
                    read_parquet_column_data(edge_file_path, &reqs)?
                } else {
                    read_text_column_data(edge_file_path, &reqs)?
                };
            }
        }

        if !use_streaming {
            // Fast in-memory path for small or flat-cardinality relations
            let mut row_offsets = vec![0u32; (src_domain_count + 1) as usize];
            let mut col_indices = Vec::with_capacity(edges_count as usize);
            let mut compiled_attrs = Vec::new();

            match sorter {
                EdgeSorter::ModeA(mut s) => {
                    if !s.has_spilled() {
                        let sorted = s.take_in_memory_sorted();
                        for e in sorted {
                            row_offsets[(e.src + 1) as usize] += 1;
                            col_indices.push(e.tgt);
                        }
                    } else {
                        s.merge_into(&scratch, |e| {
                            row_offsets[(e.src + 1) as usize] += 1;
                            col_indices.push(e.tgt);
                            Ok(())
                        })?;
                    }
                }
                EdgeSorter::ModeB(mut s, specs) => {
                    let mut attr_bufs: Vec<Vec<u8>> = specs
                        .iter()
                        .map(|sp| Vec::with_capacity((edges_count as usize) * sp.byte_width))
                        .collect();
                    let mut on_edge = |e: EdgePayload| {
                        row_offsets[(e.src + 1) as usize] += 1;
                        col_indices.push(e.tgt);
                        let bytes = e.payload.to_le_bytes();
                        for (sp, buf) in specs.iter().zip(attr_bufs.iter_mut()) {
                            buf.extend_from_slice(
                                &bytes[sp.byte_offset..sp.byte_offset + sp.byte_width],
                            );
                        }
                    };
                    if !s.has_spilled() {
                        for e in s.take_in_memory_sorted() {
                            on_edge(e);
                        }
                    } else {
                        s.merge_into(&scratch, |e| {
                            on_edge(e);
                            Ok(())
                        })?;
                    }
                    for (sp, data) in specs.into_iter().zip(attr_bufs) {
                        compiled_attrs.push(NativeColumn {
                            name: sp.name,
                            type_code: sp.type_code,
                            dimension: 1,
                            precision: sp.precision,
                            scale: sp.scale,
                            data,
                            offsets: None,
                            null_count: 0,
                            row_count: edges_count as usize,
                        });
                    }
                }
                EdgeSorter::ModeC(mut s) => {
                    let mut permutation = Vec::with_capacity(edges_count as usize);
                    if !s.has_spilled() {
                        for e in s.take_in_memory_sorted() {
                            row_offsets[(e.src + 1) as usize] += 1;
                            col_indices.push(e.tgt);
                            permutation.push(e.payload as usize);
                        }
                    } else {
                        s.merge_into(&scratch, |e| {
                            row_offsets[(e.src + 1) as usize] += 1;
                            col_indices.push(e.tgt);
                            permutation.push(e.payload as usize);
                            Ok(())
                        })?;
                    }
                    if let Some(ref attrs) = r.attributes {
                        for attr in attrs {
                            if let Some(raw_col) = raw_attr_cols.get(&attr.column) {
                                let mut reordered = reorder_native_column(raw_col, &permutation);
                                reordered.name = attr.name.clone();
                                compiled_attrs.push(reordered);
                            }
                        }
                    }
                }
            }

            for i in 0..src_domain_count as usize {
                row_offsets[i + 1] += row_offsets[i];
            }

            compiled_relations.push(CompiledRelation::InMemory {
                manifest_idx,
                src_domain: r.src_domain,
                tgt_domain: r.tgt_domain,
                edges_count,
                row_offsets,
                col_indices,
                attributes: compiled_attrs,
            });
        } else {
            // Out-of-core streaming CSR + optional CSC + optional COO + Mode B attributes
            let mut node_w = r.node_id_width.unwrap_or(4);
            if enc_id == 2 && r.node_id_width.is_none() {
                node_w = 2;
            }
            let edge_w = r.edge_index_width.unwrap_or(4);
            let src_dom_w = manifest
                .domains
                .iter()
                .find(|d| d.id == r.src_domain)
                .and_then(|d| d.dense_id_width)
                .filter(|&w| w == 2 || w == 4 || w == 8)
                .unwrap_or(node_w);
            let tgt_dom_w = manifest
                .domains
                .iter()
                .find(|d| d.id == r.tgt_domain)
                .and_then(|d| d.dense_id_width)
                .filter(|&w| w == 2 || w == 4 || w == 8)
                .unwrap_or(node_w);

            let include_csr = r.include_csr.unwrap_or(true);
            let include_csc = r.include_csc.unwrap_or(false);
            let include_coo = r.include_coo.unwrap_or(false);
            let has_attrs = r.attributes.as_ref().is_some_and(|a| !a.is_empty());

            let (csr_row_path, mut csr_row_w) = if include_csr {
                let p = scratch.next_file("csr_row_off");
                let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, File::create(&p)?);
                write_width_u64(&mut w, 0, edge_w)?;
                (Some(p), Some(w))
            } else {
                (None, None)
            };
            let (csr_col_path, mut csr_col_w) = if include_csr {
                let p = scratch.next_file("csr_col_idx");
                let w = BufWriter::with_capacity(IO_BUF_CAPACITY, File::create(&p)?);
                (Some(p), Some(w))
            } else {
                (None, None)
            };
            let (coo_src_path, mut coo_src_w, coo_tgt_path, mut coo_tgt_w) = if include_coo {
                let ps = scratch.next_file("coo_src");
                let pt = scratch.next_file("coo_tgt");
                (
                    Some(ps.clone()),
                    Some(BufWriter::with_capacity(
                        IO_BUF_CAPACITY,
                        File::create(&ps)?,
                    )),
                    Some(pt.clone()),
                    Some(BufWriter::with_capacity(
                        IO_BUF_CAPACITY,
                        File::create(&pt)?,
                    )),
                )
            } else {
                (None, None, None, None)
            };

            let mut csc_sorter = if include_csc {
                Some(ExternalPayloadSorter::new(chunk_bytes, "csc_run"))
            } else {
                None
            };

            let mut csr_written_entries: u64 = 1;
            let mut merged_edge_idx: u64 = 0;
            let mut streaming_attrs: Vec<StreamingAttrFile> = Vec::new();
            let mut in_memory_attrs: Vec<NativeColumn> = Vec::new();

            match sorter {
                EdgeSorter::ModeA(mut s) => {
                    s.merge_into(&scratch, |e| {
                        if let Some(ref mut rw) = csr_row_w {
                            let target_entries = (e.src as u64) + 1;
                            while csr_written_entries < target_entries {
                                write_width_u64(rw, merged_edge_idx, edge_w)?;
                                csr_written_entries += 1;
                            }
                        }
                        if let Some(ref mut cw) = csr_col_w {
                            write_width_u64(cw, e.tgt as u64, node_w)?;
                        }
                        if let (Some(ref mut sw), Some(ref mut tw)) =
                            (&mut coo_src_w, &mut coo_tgt_w)
                        {
                            write_width_u64(sw, e.src as u64, src_dom_w)?;
                            write_width_u64(tw, e.tgt as u64, tgt_dom_w)?;
                        }
                        if let Some(ref mut csc) = csc_sorter {
                            csc.push(
                                EdgePayload {
                                    src: e.tgt,
                                    tgt: e.src,
                                    payload: merged_edge_idx,
                                },
                                &scratch,
                            )?;
                        }
                        merged_edge_idx += 1;
                        Ok(())
                    })?;
                }
                EdgeSorter::ModeB(mut s, specs) => {
                    let mut attr_writers: Vec<(ModeBAttrSpec, PathBuf, BufWriter<File>)> =
                        Vec::with_capacity(specs.len());
                    for sp in specs {
                        let ap = scratch.next_file(&format!("edge_attr_{}", sp.name));
                        let aw = BufWriter::with_capacity(IO_BUF_CAPACITY, File::create(&ap)?);
                        attr_writers.push((sp, ap, aw));
                    }

                    s.merge_into(&scratch, |e| {
                        if let Some(ref mut rw) = csr_row_w {
                            let target_entries = (e.src as u64) + 1;
                            while csr_written_entries < target_entries {
                                write_width_u64(rw, merged_edge_idx, edge_w)?;
                                csr_written_entries += 1;
                            }
                        }
                        if let Some(ref mut cw) = csr_col_w {
                            write_width_u64(cw, e.tgt as u64, node_w)?;
                        }
                        if let (Some(ref mut sw), Some(ref mut tw)) =
                            (&mut coo_src_w, &mut coo_tgt_w)
                        {
                            write_width_u64(sw, e.src as u64, src_dom_w)?;
                            write_width_u64(tw, e.tgt as u64, tgt_dom_w)?;
                        }
                        let bytes = e.payload.to_le_bytes();
                        for (sp, _, aw) in &mut attr_writers {
                            aw.write_all(&bytes[sp.byte_offset..sp.byte_offset + sp.byte_width])?;
                        }
                        if let Some(ref mut csc) = csc_sorter {
                            csc.push(
                                EdgePayload {
                                    src: e.tgt,
                                    tgt: e.src,
                                    payload: merged_edge_idx,
                                },
                                &scratch,
                            )?;
                        }
                        merged_edge_idx += 1;
                        Ok(())
                    })?;

                    for (sp, ap, mut aw) in attr_writers {
                        aw.flush()?;
                        drop(aw);
                        streaming_attrs.push(StreamingAttrFile {
                            name: sp.name,
                            type_code: sp.type_code,
                            dimension: 1,
                            precision: sp.precision,
                            scale: sp.scale,
                            path: ap,
                            byte_len: merged_edge_idx * (sp.byte_width as u64),
                        });
                    }
                }
                EdgeSorter::ModeC(mut s) => {
                    let mut permutation = Vec::with_capacity(edges_count as usize);
                    s.merge_into(&scratch, |e| {
                        if let Some(ref mut rw) = csr_row_w {
                            let target_entries = (e.src as u64) + 1;
                            while csr_written_entries < target_entries {
                                write_width_u64(rw, merged_edge_idx, edge_w)?;
                                csr_written_entries += 1;
                            }
                        }
                        if let Some(ref mut cw) = csr_col_w {
                            write_width_u64(cw, e.tgt as u64, node_w)?;
                        }
                        if let (Some(ref mut sw), Some(ref mut tw)) =
                            (&mut coo_src_w, &mut coo_tgt_w)
                        {
                            write_width_u64(sw, e.src as u64, src_dom_w)?;
                            write_width_u64(tw, e.tgt as u64, tgt_dom_w)?;
                        }
                        permutation.push(e.payload as usize);
                        if let Some(ref mut csc) = csc_sorter {
                            csc.push(
                                EdgePayload {
                                    src: e.tgt,
                                    tgt: e.src,
                                    payload: merged_edge_idx,
                                },
                                &scratch,
                            )?;
                        }
                        merged_edge_idx += 1;
                        Ok(())
                    })?;
                    if let Some(ref attrs) = r.attributes {
                        for attr in attrs {
                            if let Some(raw_col) = raw_attr_cols.get(&attr.column) {
                                let mut reordered = reorder_native_column(raw_col, &permutation);
                                reordered.name = attr.name.clone();
                                in_memory_attrs.push(reordered);
                            }
                        }
                    }
                }
            }

            // Flush & close CSR/COO files
            if let Some(mut rw) = csr_row_w {
                rw.flush()?;
            }
            if let Some(mut cw) = csr_col_w {
                cw.flush()?;
            }
            if let Some(mut sw) = coo_src_w {
                sw.flush()?;
            }
            if let Some(mut tw) = coo_tgt_w {
                tw.flush()?;
            }

            let node_w_bytes: u64 = match node_w {
                2 => 2,
                8 => 8,
                _ => 4,
            };
            let src_w_bytes: u64 = match src_dom_w {
                2 => 2,
                8 => 8,
                _ => 4,
            };
            let tgt_w_bytes: u64 = match tgt_dom_w {
                2 => 2,
                8 => 8,
                _ => 4,
            };
            let edge_w_bytes: u64 = if edge_w == 8 { 8 } else { 4 };

            // Merge CSC if requested
            let (csc_row_off, csc_col_idx, csc_edge_ids) = if let Some(mut csc) = csc_sorter {
                let p_row = scratch.next_file("csc_row_off");
                let p_col = scratch.next_file("csc_col_idx");
                let mut w_row = BufWriter::with_capacity(IO_BUF_CAPACITY, File::create(&p_row)?);
                write_width_u64(&mut w_row, 0, edge_w)?;
                let mut w_col = BufWriter::with_capacity(IO_BUF_CAPACITY, File::create(&p_col)?);

                let emit_eids = has_attrs && merged_edge_idx > 0;
                let (p_eid, mut w_eid) = if emit_eids {
                    let pe = scratch.next_file("csc_edge_ids");
                    let we = BufWriter::with_capacity(IO_BUF_CAPACITY, File::create(&pe)?);
                    (Some(pe), Some(we))
                } else {
                    (None, None)
                };

                let mut csc_written_entries: u64 = 1;
                let mut csc_edge_count: u64 = 0;

                csc.merge_into(&scratch, |e| {
                    // e.src is tgt_node, e.tgt is src_node, e.payload is csr_edge_idx
                    let target_entries = (e.src as u64) + 1;
                    while csc_written_entries < target_entries {
                        write_width_u64(&mut w_row, csc_edge_count, edge_w)?;
                        csc_written_entries += 1;
                    }
                    write_width_u64(&mut w_col, e.tgt as u64, src_dom_w)?;
                    if let Some(ref mut we) = w_eid {
                        write_width_u64(we, e.payload, edge_w)?;
                    }
                    csc_edge_count += 1;
                    Ok(())
                })?;

                w_row.flush()?;
                w_col.flush()?;
                if let Some(mut we) = w_eid {
                    we.flush()?;
                }

                (
                    Some((p_row, csc_written_entries)),
                    Some((p_col, csc_edge_count * src_w_bytes)),
                    p_eid.map(|pe| (pe, csc_edge_count * edge_w_bytes)),
                )
            } else {
                (None, None, None)
            };

            compiled_relations.push(CompiledRelation::Streaming {
                manifest_idx,
                src_domain: r.src_domain,
                tgt_domain: r.tgt_domain,
                edges_count: merged_edge_idx,
                node_w,
                edge_w,
                csr_row_off: csr_row_path.map(|p| (p, csr_written_entries)),
                csr_col_idx: csr_col_path.map(|p| (p, merged_edge_idx * node_w_bytes)),
                csc_row_off,
                csc_col_idx,
                csc_edge_ids,
                coo_src: coo_src_path.map(|p| (p, merged_edge_idx * src_w_bytes)),
                coo_tgt: coo_tgt_path.map(|p| (p, merged_edge_idx * tgt_w_bytes)),
                streaming_attrs,
                in_memory_attrs,
            });
        }
    }

    // Add domain metadata to SnapshotWriter
    for d in &manifest.domains {
        let node_count = domain_node_maps
            .get(&d.id)
            .map(|m| m.len() as u64)
            .unwrap_or(0);
        writer.add_domain(d.id, parse_key_type(&d.key_type), &d.name);
        if let Some(w) = d.dense_id_width {
            writer.set_domain_dense_id_width(d.id, w);
        }
        writer.set_domain_node_count(d.id, node_count);
    }

    // Add physical relations to SnapshotWriter
    let mut rel_name_to_id: HashMap<String, u16> = HashMap::new();
    for (seq_idx, cr) in compiled_relations.into_iter().enumerate() {
        match cr {
            CompiledRelation::InMemory {
                manifest_idx,
                src_domain,
                tgt_domain,
                edges_count,
                mut row_offsets,
                col_indices,
                attributes,
            } => {
                let r_def = &manifest.relations[manifest_idx];
                let final_src_count = domain_node_maps
                    .get(&src_domain)
                    .map(|m| m.len())
                    .unwrap_or(0);
                while row_offsets.len() < final_src_count + 1 {
                    row_offsets.push(edges_count as u32);
                }

                writer.add_relation(
                    src_domain,
                    tgt_domain,
                    final_src_count as u64,
                    edges_count,
                    row_offsets,
                    col_indices,
                );
                let rel_idx = seq_idx;

                let default_rel_name = r_def
                    .file
                    .as_deref()
                    .and_then(|f| Path::new(f).file_stem())
                    .and_then(|s| s.to_str())
                    .unwrap_or("RELATION");
                let rel_name = r_def.name.as_deref().unwrap_or(default_rel_name);
                writer.set_relation_name(rel_idx, rel_name);
                rel_name_to_id.insert(rel_name.to_string(), rel_idx as u16);

                if let Some(inc_csr) = r_def.include_csr {
                    writer.set_relation_include_csr(rel_idx, inc_csr);
                }
                if r_def.include_csc.unwrap_or(false) {
                    writer.set_relation_include_csc(rel_idx, true);
                }
                if r_def.include_coo.unwrap_or(false) {
                    writer.set_relation_coo(rel_idx, r_def.coo_order.unwrap_or(0));
                }

                let mut node_w = r_def.node_id_width.unwrap_or(4);
                let edge_w = r_def.edge_index_width.unwrap_or(4);
                if let Some(ref enc_str) = r_def.encoding {
                    let enc_id = parse_encoding_id(enc_str);
                    writer.set_relation_encoding(rel_idx, enc_id);
                    if enc_id == 2 && r_def.node_id_width.is_none() {
                        node_w = 2;
                    }
                }
                writer.set_relation_widths(rel_idx, node_w, edge_w);

                if let Some(ref card_str) = r_def.cardinality {
                    writer.set_relation_section_features(rel_idx, parse_cardinality_bits(card_str));
                }

                for attr in attributes {
                    writer.add_attribute_to_relation_with_meta(
                        rel_idx,
                        &attr.name,
                        attr.type_code,
                        attr.dimension,
                        attr.precision,
                        attr.scale,
                        attr.data,
                        attr.offsets,
                    );
                }
            }
            CompiledRelation::Streaming {
                manifest_idx,
                src_domain,
                tgt_domain,
                edges_count,
                node_w,
                edge_w,
                csr_row_off,
                csr_col_idx,
                csc_row_off,
                csc_col_idx,
                csc_edge_ids,
                coo_src,
                coo_tgt,
                streaming_attrs,
                in_memory_attrs,
            } => {
                let r_def = &manifest.relations[manifest_idx];
                let final_src_count = domain_node_maps
                    .get(&src_domain)
                    .map(|m| m.len() as u64)
                    .unwrap_or(0);
                let final_tgt_count = domain_node_maps
                    .get(&tgt_domain)
                    .map(|m| m.len() as u64)
                    .unwrap_or(0);

                // Pad CSR & CSC row_offsets files to final domain node counts
                let csr_row_src = if let Some((path, written)) = csr_row_off {
                    let len =
                        pad_row_offsets_file(&path, written, final_src_count, edges_count, edge_w)?;
                    Some(PayloadSource::from_temp_file(path, len))
                } else {
                    None
                };
                let csr_col_src = csr_col_idx.map(|(p, len)| PayloadSource::from_temp_file(p, len));

                let csc_row_src = if let Some((path, written)) = csc_row_off {
                    let len =
                        pad_row_offsets_file(&path, written, final_tgt_count, edges_count, edge_w)?;
                    Some(PayloadSource::from_temp_file(path, len))
                } else {
                    None
                };
                let csc_col_src = csc_col_idx.map(|(p, len)| PayloadSource::from_temp_file(p, len));
                let csc_eid_src =
                    csc_edge_ids.map(|(p, len)| PayloadSource::from_temp_file(p, len));
                let coo_src_src = coo_src.map(|(p, len)| PayloadSource::from_temp_file(p, len));
                let coo_tgt_src = coo_tgt.map(|(p, len)| PayloadSource::from_temp_file(p, len));

                let files = StreamingRelationFiles {
                    csr_row_off: csr_row_src,
                    csr_col_idx: csr_col_src,
                    csc_row_off: csc_row_src,
                    csc_col_idx: csc_col_src,
                    csc_edge_ids: csc_eid_src,
                    coo_src: coo_src_src,
                    coo_tgt: coo_tgt_src,
                };

                let rel_idx = writer.add_relation_streaming(
                    src_domain,
                    tgt_domain,
                    final_src_count,
                    edges_count,
                    files,
                );

                let default_rel_name = r_def
                    .file
                    .as_deref()
                    .and_then(|f| Path::new(f).file_stem())
                    .and_then(|s| s.to_str())
                    .unwrap_or("RELATION");
                let rel_name = r_def.name.as_deref().unwrap_or(default_rel_name);
                writer.set_relation_name(rel_idx, rel_name);
                rel_name_to_id.insert(rel_name.to_string(), rel_idx as u16);

                if let Some(inc_csr) = r_def.include_csr {
                    writer.set_relation_include_csr(rel_idx, inc_csr);
                }
                if r_def.include_csc.unwrap_or(false) {
                    writer.set_relation_include_csc(rel_idx, true);
                }
                if r_def.include_coo.unwrap_or(false) {
                    writer.set_relation_coo(rel_idx, r_def.coo_order.unwrap_or(0));
                }
                if let Some(ref enc_str) = r_def.encoding {
                    writer.set_relation_encoding(rel_idx, parse_encoding_id(enc_str));
                }
                writer.set_relation_widths(rel_idx, node_w, edge_w);

                if let Some(ref card_str) = r_def.cardinality {
                    writer.set_relation_section_features(rel_idx, parse_cardinality_bits(card_str));
                }

                for sa in streaming_attrs {
                    writer.add_attribute_to_relation_file(
                        rel_idx,
                        &sa.name,
                        sa.type_code,
                        sa.dimension,
                        sa.precision,
                        sa.scale,
                        PayloadSource::from_temp_file(sa.path, sa.byte_len),
                        None,
                    );
                }
                for attr in in_memory_attrs {
                    writer.add_attribute_to_relation_with_meta(
                        rel_idx,
                        &attr.name,
                        attr.type_code,
                        attr.dimension,
                        attr.precision,
                        attr.scale,
                        attr.data,
                        attr.offsets,
                    );
                }
            }
        }
    }

    // Add virtual super-relations (Spec v0.10.0 §2.4 IMP_REL_FEATURE_VIRTUAL)
    for manifest_idx in deferred_virtual_relations {
        let r_def = &manifest.relations[manifest_idx];
        let v_name = r_def.name.as_deref().unwrap_or("VIRTUAL_RELATION");
        let comp_names = r_def.virtual_components.as_ref().unwrap();
        let mut comp_ids = Vec::with_capacity(comp_names.len());
        for cname in comp_names {
            let cid = rel_name_to_id.get(cname).copied().ok_or_else(|| {
                format!(
                    "Virtual relation '{}' references unknown physical relation '{}'",
                    v_name, cname
                )
            })?;
            comp_ids.push(cid);
        }
        let src_node_count = domain_node_maps
            .get(&r_def.src_domain)
            .map(|m| m.len() as u64)
            .unwrap_or(0);
        let v_idx = writer.add_virtual_relation(
            r_def.src_domain,
            r_def.tgt_domain,
            src_node_count,
            v_name,
            comp_ids,
        );
        rel_name_to_id.insert(v_name.to_string(), v_idx as u16);
    }

    // Add inline domain attributes to SnapshotWriter & resolve key_attr_index (Spec v0.10.0 §5.1)
    let mut domain_key_attr_indices: HashMap<u16, u16> = HashMap::new();
    for d in &manifest.domains {
        let id_col = d.id_column.as_deref().unwrap_or("id");
        let mut resolved_key_attr: Option<u16> = None;

        if let Some(ref attr_defs) = d.attributes {
            for (idx, ad) in attr_defs.iter().enumerate() {
                if let Some(ref explicit_key_attr) = d.key_attribute {
                    if ad.name == *explicit_key_attr {
                        resolved_key_attr = Some(idx as u16);
                        break;
                    }
                } else if ad.column == id_col {
                    resolved_key_attr = Some(idx as u16);
                    break;
                }
            }
        }

        if let Some(domain_attrs) = compiled_domain_attributes.remove(&d.id) {
            for attr in domain_attrs {
                writer.add_attribute_to_domain_with_meta(
                    d.id,
                    &attr.name,
                    attr.type_code,
                    attr.dimension,
                    attr.precision,
                    attr.scale,
                    attr.data,
                    attr.offsets,
                );
            }
        }

        if let Some(k_idx) = resolved_key_attr {
            writer.set_domain_key_attr(d.id, k_idx);
            domain_key_attr_indices.insert(d.id, k_idx);
        }
    }

    // Attach external sidecar embeddings from manifest.embeddings + CLI --embeddings
    let mut all_embedding_specs: Vec<String> = manifest.embeddings.clone().unwrap_or_default();
    all_embedding_specs.extend_from_slice(&opts.embeddings);
    for emb_spec_str in &all_embedding_specs {
        let espec = crate::embeddings::EmbeddingAttachmentSpec::parse(emb_spec_str)?;
        let dom = manifest
            .domains
            .iter()
            .find(|d| d.name == espec.domain_name || d.id.to_string() == espec.domain_name)
            .ok_or_else(|| {
                format!(
                    "Domain '{}' in --embeddings spec not found in manifest",
                    espec.domain_name
                )
            })?;
        let resolved_path = if espec.file_path.is_absolute() || espec.file_path.exists() {
            espec.file_path.clone()
        } else {
            base_dir.join(&espec.file_path)
        };
        let loaded = crate::embeddings::load_embeddings_from_path(
            &resolved_path,
            espec.selector.as_deref(),
            espec.normalize,
        )?;
        let dom_map = domain_node_maps.get(&dom.id);
        let mut dom_node_count = dom_map.map(|m| m.len()).unwrap_or(0);
        if dom_node_count == 0 && loaded.num_vectors > 0 {
            dom_node_count = loaded.num_vectors;
            writer.set_domain_node_count(dom.id, dom_node_count as u64);
        }
        let aligned_vecs = loaded.align_to_domain_with_lookup(
            dom_node_count,
            dom_map.map(|m| move |k: &str| m.get_str(k)),
        )?;
        let mut vec_bytes = Vec::with_capacity(aligned_vecs.len() * 4);
        for &v in &aligned_vecs {
            vec_bytes.extend_from_slice(&v.to_le_bytes());
        }
        if !is_stdout {
            println!(
                "  Attached embedding attribute '{}.{}' ({}x{} Float32 from {})",
                dom.name,
                espec.attr_name,
                dom_node_count,
                loaded.dimension,
                resolved_path.display()
            );
        }
        writer.add_attribute_to_domain(
            dom.id,
            &espec.attr_name,
            impulse_graph::spec::BaseDataType::Float32 as u8,
            loaded.dimension as u32,
            vec_bytes,
            None,
        );
    }

    // Stream Domain Indexes (_domain_index, IMP_INDEX_MINIMAL_PERFECT_HASH = 4) directly to scratch files
    for d in &manifest.domains {
        let map = domain_node_maps.get(&d.id).unwrap();
        let (idx_path, total_len) = write_streaming_domain_index(d.id, map, &scratch)?;
        let key_attr_idx = domain_key_attr_indices.get(&d.id).copied().unwrap_or(0);
        writer.add_index_file(
            d.id,
            0xFFFF,
            key_attr_idx,
            4, // IMP_INDEX_MINIMAL_PERFECT_HASH
            "_domain_index",
            PayloadSource::from_temp_file(idx_path, total_len),
        );
    }

    // Release domain key maps before Vamana / final streaming write
    drop(domain_node_maps);

    // Build Vamana ANN Secondary Indices (IMP_INDEX_VAMANA_ANN = 8)
    let mut all_vector_indices: Vec<String> = manifest.vector_indices.clone().unwrap_or_default();
    all_vector_indices.extend_from_slice(&opts.vector_indices);
    for v_spec_str in &all_vector_indices {
        let vspec = crate::embeddings::VectorIndexSpec::parse(v_spec_str)?;
        let dom = manifest
            .domains
            .iter()
            .find(|d| d.name == vspec.domain_name || d.id.to_string() == vspec.domain_name)
            .ok_or_else(|| {
                format!(
                    "Domain '{}' in --vector-index spec not found in manifest",
                    vspec.domain_name
                )
            })?;
        if !is_stdout {
            println!(
                "  Building IMP_INDEX_VAMANA_ANN (0x08) '{}' on {}.{} (R={}, L={}, alpha={:.2}, metric={}, quant={})...",
                vspec.index_name,
                dom.name,
                vspec.attr_name,
                vspec.config.max_degree_r,
                vspec.config.ef_construction,
                vspec.config.alpha,
                vspec.config.metric.name(),
                vspec.config.quant_type.name()
            );
        }
        writer.add_vamana_index(dom.id, &vspec.attr_name, &vspec.index_name, &vspec.config)?;
    }

    if is_stdout {
        let stdout = io::stdout();
        let mut handle = BufWriter::new(stdout.lock());
        writer.finalize_to_writer(&mut handle)?;
        handle.flush()?;
    } else {
        writer.finalize()?;
        println!("SUCCESS: Compiled snapshot to {}", output_path.display());
    }

    Ok(())
}
