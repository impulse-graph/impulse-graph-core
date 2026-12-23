//! Spec v0.10.0 Binary Snapshot Generator / Writer

use crate::spec::*;
use std::fs::File;
use std::io::{BufWriter, Read, Write};
use std::path::PathBuf;

pub enum PayloadSource {
    Memory(Vec<u8>),
    File {
        path: PathBuf,
        len: u64,
        delete_on_drop: bool,
    },
}

impl PayloadSource {
    pub fn from_vec(v: Vec<u8>) -> Self {
        Self::Memory(v)
    }

    pub fn from_temp_file(path: PathBuf, len: u64) -> Self {
        Self::File {
            path,
            len,
            delete_on_drop: true,
        }
    }

    pub fn len(&self) -> u64 {
        match self {
            Self::Memory(v) => v.len() as u64,
            Self::File { len, .. } => *len,
        }
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    pub fn stream_to<W: Write>(&self, out: &mut W) -> Result<(), ImpulseError> {
        match self {
            Self::Memory(v) => {
                out.write_all(v).map_err(|_| ImpulseError::IoFailure)?;
                Ok(())
            }
            Self::File { path, len, .. } => {
                if *len == 0 {
                    return Ok(());
                }
                let mut file = File::open(path).map_err(|_| ImpulseError::IoFailure)?;
                let mut buf = vec![0u8; 64 * 1024];
                let mut remaining = *len;
                while remaining > 0 {
                    let to_read = (remaining as usize).min(buf.len());
                    let n = file
                        .read(&mut buf[..to_read])
                        .map_err(|_| ImpulseError::IoFailure)?;
                    if n == 0 {
                        return Err(ImpulseError::IoFailure);
                    }
                    out.write_all(&buf[..n])
                        .map_err(|_| ImpulseError::IoFailure)?;
                    remaining -= n as u64;
                }
                Ok(())
            }
        }
    }

    fn open_reader(&self) -> Result<Box<dyn Read + '_>, ImpulseError> {
        match self {
            Self::Memory(v) => Ok(Box::new(std::io::Cursor::new(v.as_slice()))),
            Self::File { path, .. } => {
                let file = File::open(path).map_err(|_| ImpulseError::IoFailure)?;
                Ok(Box::new(std::io::BufReader::with_capacity(64 * 1024, file)))
            }
        }
    }

    fn bytes_equal(&self, other: &Self) -> Result<bool, ImpulseError> {
        if self.len() != other.len() {
            return Ok(false);
        }
        let mut r1 = self.open_reader()?;
        let mut r2 = other.open_reader()?;
        let mut b1 = [0u8; 64 * 1024];
        let mut b2 = [0u8; 64 * 1024];
        let mut remaining = self.len();
        while remaining > 0 {
            let to_read = (remaining as usize).min(b1.len());
            r1.read_exact(&mut b1[..to_read])
                .map_err(|_| ImpulseError::IoFailure)?;
            r2.read_exact(&mut b2[..to_read])
                .map_err(|_| ImpulseError::IoFailure)?;
            if b1[..to_read] != b2[..to_read] {
                return Ok(false);
            }
            remaining -= to_read as u64;
        }
        Ok(true)
    }

    fn read_all_bytes(&self) -> Result<std::borrow::Cow<'_, [u8]>, String> {
        match self {
            Self::Memory(v) => Ok(std::borrow::Cow::Borrowed(v.as_slice())),
            Self::File { path, len, .. } => {
                let mut file = File::open(path)
                    .map_err(|e| format!("Failed to open payload file {:?}: {}", path, e))?;
                let mut buf = vec![0u8; *len as usize];
                file.read_exact(&mut buf)
                    .map_err(|e| format!("Failed to read payload file {:?}: {}", path, e))?;
                Ok(std::borrow::Cow::Owned(buf))
            }
        }
    }
}

impl Drop for PayloadSource {
    fn drop(&mut self) {
        if let Self::File {
            path,
            delete_on_drop: true,
            ..
        } = self
        {
            let _ = std::fs::remove_file(path);
        }
    }
}

pub struct StreamingRelationFiles {
    pub csr_row_off: Option<PayloadSource>,
    pub csr_col_idx: Option<PayloadSource>,
    pub csc_row_off: Option<PayloadSource>,
    pub csc_col_idx: Option<PayloadSource>,
    pub csc_edge_ids: Option<PayloadSource>,
    pub coo_src: Option<PayloadSource>,
    pub coo_tgt: Option<PayloadSource>,
}

struct CountingWriter<W: Write> {
    inner: W,
    written: u64,
}

impl<W: Write> CountingWriter<W> {
    fn new(inner: W) -> Self {
        Self { inner, written: 0 }
    }

    fn write_all_checked(&mut self, buf: &[u8]) -> Result<(), ImpulseError> {
        self.inner
            .write_all(buf)
            .map_err(|_| ImpulseError::IoFailure)?;
        self.written += buf.len() as u64;
        Ok(())
    }

    fn pad_to(&mut self, align: u64) -> Result<(), ImpulseError> {
        const ZEROS: [u8; 4096] = [0u8; 4096];
        let rem = self.written % align;
        if rem != 0 {
            let mut need = align - rem;
            while need > 0 {
                let chunk = (need as usize).min(ZEROS.len());
                self.write_all_checked(&ZEROS[..chunk])?;
                need -= chunk as u64;
            }
        }
        Ok(())
    }

    fn stream_source(&mut self, src: &PayloadSource) -> Result<(), ImpulseError> {
        src.stream_to(&mut self.inner)?;
        self.written += src.len();
        Ok(())
    }
}

fn write_u32_slice_packed<W: Write>(
    cw: &mut CountingWriter<W>,
    vals: &[u32],
    width: u8,
) -> Result<(), ImpulseError> {
    let mut chunk_buf = [0u8; 8192];
    let mut pos = 0usize;
    match width {
        2 => {
            for &v in vals {
                let b = (v as u16).to_le_bytes();
                chunk_buf[pos..pos + 2].copy_from_slice(&b);
                pos += 2;
                if pos == chunk_buf.len() {
                    cw.write_all_checked(&chunk_buf[..pos])?;
                    pos = 0;
                }
            }
        }
        8 => {
            for &v in vals {
                let b = (v as u64).to_le_bytes();
                chunk_buf[pos..pos + 8].copy_from_slice(&b);
                pos += 8;
                if pos == chunk_buf.len() {
                    cw.write_all_checked(&chunk_buf[..pos])?;
                    pos = 0;
                }
            }
        }
        _ => {
            for &v in vals {
                let b = v.to_le_bytes();
                chunk_buf[pos..pos + 4].copy_from_slice(&b);
                pos += 4;
                if pos == chunk_buf.len() {
                    cw.write_all_checked(&chunk_buf[..pos])?;
                    pos = 0;
                }
            }
        }
    }
    if pos > 0 {
        cw.write_all_checked(&chunk_buf[..pos])?;
    }
    Ok(())
}

struct PreparedCsc {
    row_offsets: Vec<u32>,
    col_indices: Vec<u32>,
    edge_ids: Vec<u32>,
    src_width: u8,
}

struct PreparedCoo {
    srcs: Vec<u32>,
    tgts: Vec<u32>,
    src_width: u8,
    tgt_width: u8,
}

#[derive(Default)]
struct PreparedRelationData {
    flat_targets: Option<Vec<u32>>,
    csc: Option<PreparedCsc>,
    coo: Option<PreparedCoo>,
}

pub struct AttributeField {
    pub name: String,
    pub type_code: u8,
    pub dimension: u32,
    pub precision: u16,
    pub scale: u8,
    pub data: PayloadSource,
    pub offsets: Option<PayloadSource>,
    pub data_offset: u64,
    pub data_bytes: u64,
    pub offsets_offset: u64,
    pub offsets_bytes: u64,
}

pub struct WriterIndex {
    pub domain_id: u16,
    pub relation_id: u16,
    pub attribute_index: u16,
    pub index_type: u8,
    pub name: String,
    pub data: PayloadSource,
    pub payload_feature_mask: u64,
    pub data_offset: u64,
    pub data_bytes: u64,
}

pub struct WriterDomain {
    pub domain_id: u16,
    pub key_type: KeyType,
    pub name: String,
    pub node_count: u64,
    pub key_attr_index: u16,
    pub dense_id_width: u8,
    pub attributes: Vec<AttributeField>,
}

pub struct WriterRelation {
    pub relation_id: u16,
    pub src_domain_id: u16,
    pub tgt_domain_id: u16,
    pub encoding_id: u8,
    pub node_id_width: u8,
    pub edge_index_width: u8,
    pub name: String,
    pub node_count: u64,
    pub edge_count: u64,
    pub section_features: u64,
    pub row_offsets: Vec<u32>,
    pub col_indices: Vec<u32>,
    pub coo_src_indices: Option<Vec<u32>>,
    pub csc_override: Option<(Vec<u32>, Vec<u32>)>,
    pub streaming_files: Option<StreamingRelationFiles>,
    pub virtual_component_ids: Vec<u16>,
    pub include_csr: bool,
    pub include_csc: bool,
    pub include_coo: bool,
    pub coo_order: u8,
    pub attributes: Vec<AttributeField>,
    pub csr_row_off_offset: u64,
    pub csr_row_off_bytes: u64,
    pub csr_col_idx_offset: u64,
    pub csr_col_idx_bytes: u64,
    pub csc_row_off_offset: u64,
    pub csc_row_off_bytes: u64,
    pub csc_col_idx_offset: u64,
    pub csc_col_idx_bytes: u64,
    pub csc_edge_id_offset: u64,
    pub coo_src_offset: u64,
    pub coo_src_bytes: u64,
    pub coo_tgt_offset: u64,
    pub coo_tgt_bytes: u64,
    pub coo_edge_id_offset: u64,
    pub coo_edge_id_bytes: u64,
}

pub struct SnapshotWriter {
    output_path: String,
    global_required_features: u64,
    domains: Vec<WriterDomain>,
    relations: Vec<WriterRelation>,
    indexes: Vec<WriterIndex>,
    metadata: std::collections::HashMap<String, String>,
}

impl SnapshotWriter {
    pub fn new(output_path: &str) -> Self {
        Self {
            output_path: output_path.to_string(),
            global_required_features: IMPULSE_FEAT_4KB_PAGE_ALIGNED,
            domains: Vec::new(),
            relations: Vec::new(),
            indexes: Vec::new(),
            metadata: std::collections::HashMap::new(),
        }
    }

    pub fn set_metadata(&mut self, metadata: std::collections::HashMap<String, String>) {
        self.metadata = metadata;
    }

    pub fn add_domain(&mut self, domain_id: u16, key_type: KeyType, name: &str) {
        if let Some(existing) = self.domains.iter_mut().find(|d| d.domain_id == domain_id) {
            existing.key_type = key_type;
            existing.name = name.to_string();
        } else {
            self.domains.push(WriterDomain {
                domain_id,
                key_type,
                name: name.to_string(),
                node_count: 0,
                key_attr_index: 0xFFFF,
                dense_id_width: 0,
                attributes: Vec::new(),
            });
        }
    }

    pub fn set_domain_key_attr(&mut self, domain_id: u16, key_attr_index: u16) {
        if let Some(dom) = self.domains.iter_mut().find(|d| d.domain_id == domain_id) {
            dom.key_attr_index = key_attr_index;
        }
    }

    pub fn set_domain_dense_id_width(&mut self, domain_id: u16, width: u8) {
        if let Some(dom) = self.domains.iter_mut().find(|d| d.domain_id == domain_id) {
            dom.dense_id_width = width;
        }
    }

    pub fn set_relation_coo(&mut self, relation_index: usize, coo_order: u8) {
        if let Some(rel) = self.relations.get_mut(relation_index) {
            rel.include_coo = true;
            rel.coo_order = coo_order;
        }
    }

    pub fn add_relation(
        &mut self,
        src_domain_id: u16,
        tgt_domain_id: u16,
        node_count: u64,
        edge_count: u64,
        row_offsets: Vec<u32>,
        col_indices: Vec<u32>,
    ) {
        let relation_id = self.relations.len() as u16;
        self.relations.push(WriterRelation {
            relation_id,
            src_domain_id,
            tgt_domain_id,
            encoding_id: EncodingType::Raw.to_u8(),
            node_id_width: 4,
            edge_index_width: 4,
            name: String::new(),
            node_count,
            edge_count,
            section_features: 0,
            row_offsets,
            col_indices,
            coo_src_indices: None,
            csc_override: None,
            streaming_files: None,
            virtual_component_ids: Vec::new(),
            include_csr: true,
            include_csc: false,
            include_coo: false,
            coo_order: 0,
            attributes: Vec::new(),
            csr_row_off_offset: 0,
            csr_row_off_bytes: 0,
            csr_col_idx_offset: 0,
            csr_col_idx_bytes: 0,
            csc_row_off_offset: 0,
            csc_row_off_bytes: 0,
            csc_col_idx_offset: 0,
            csc_col_idx_bytes: 0,
            csc_edge_id_offset: 0,
            coo_src_offset: 0,
            coo_src_bytes: 0,
            coo_tgt_offset: 0,
            coo_tgt_bytes: 0,
            coo_edge_id_offset: 0,
            coo_edge_id_bytes: 0,
        });
    }

    pub fn add_relation_streaming(
        &mut self,
        src_domain_id: u16,
        tgt_domain_id: u16,
        node_count: u64,
        edge_count: u64,
        files: StreamingRelationFiles,
    ) -> usize {
        let idx = self.relations.len();
        let relation_id = idx as u16;
        let include_csr = files.csr_row_off.is_some() && files.csr_col_idx.is_some();
        let include_csc = files.csc_row_off.is_some() && files.csc_col_idx.is_some();
        let include_coo = files.coo_src.is_some() && files.coo_tgt.is_some();
        self.relations.push(WriterRelation {
            relation_id,
            src_domain_id,
            tgt_domain_id,
            encoding_id: EncodingType::Raw.to_u8(),
            node_id_width: 4,
            edge_index_width: 4,
            name: String::new(),
            node_count,
            edge_count,
            section_features: 0,
            row_offsets: Vec::new(),
            col_indices: Vec::new(),
            coo_src_indices: None,
            csc_override: None,
            streaming_files: Some(files),
            virtual_component_ids: Vec::new(),
            include_csr,
            include_csc,
            include_coo,
            coo_order: 0,
            attributes: Vec::new(),
            csr_row_off_offset: 0,
            csr_row_off_bytes: 0,
            csr_col_idx_offset: 0,
            csr_col_idx_bytes: 0,
            csc_row_off_offset: 0,
            csc_row_off_bytes: 0,
            csc_col_idx_offset: 0,
            csc_col_idx_bytes: 0,
            csc_edge_id_offset: 0,
            coo_src_offset: 0,
            coo_src_bytes: 0,
            coo_tgt_offset: 0,
            coo_tgt_bytes: 0,
            coo_edge_id_offset: 0,
            coo_edge_id_bytes: 0,
        });
        idx
    }

    pub fn add_virtual_relation(
        &mut self,
        src_domain_id: u16,
        tgt_domain_id: u16,
        node_count: u64,
        name: &str,
        component_rel_ids: Vec<u16>,
    ) -> usize {
        let idx = self.relations.len();
        self.add_relation(
            src_domain_id,
            tgt_domain_id,
            node_count,
            0,
            Vec::new(),
            Vec::new(),
        );
        self.relations[idx].name = name.to_string();
        self.relations[idx].section_features |= IMP_REL_FEATURE_VIRTUAL;
        self.relations[idx].virtual_component_ids = component_rel_ids;
        idx
    }

    pub fn set_domain_node_count(&mut self, domain_id: u16, node_count: u64) {
        if let Some(dom) = self.domains.iter_mut().find(|d| d.domain_id == domain_id) {
            dom.node_count = node_count;
        }
    }

    pub fn set_relation_name(&mut self, relation_index: usize, name: &str) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].name = name.to_string();
        }
    }

    pub fn set_relation_include_csr(&mut self, relation_index: usize, include_csr: bool) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].include_csr = include_csr;
        }
    }

    pub fn set_relation_include_csc(&mut self, relation_index: usize, include_csc: bool) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].include_csc = include_csc;
        }
    }

    pub fn set_relation_section_features(&mut self, relation_index: usize, features: u64) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].section_features = features;
        }
    }

    pub fn set_relation_coo_sources(&mut self, relation_index: usize, src_indices: Vec<u32>) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].coo_src_indices = Some(src_indices);
        }
    }

    pub fn set_relation_csc_override(
        &mut self,
        relation_index: usize,
        csc_row_offsets: Vec<u32>,
        csc_col_indices: Vec<u32>,
    ) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].csc_override = Some((csc_row_offsets, csc_col_indices));
            self.relations[relation_index].include_csc = true;
        }
    }

    pub fn set_relation_virtual_components(
        &mut self,
        relation_index: usize,
        component_rel_ids: Vec<u16>,
    ) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].section_features |= IMP_REL_FEATURE_VIRTUAL;
            self.relations[relation_index].virtual_component_ids = component_rel_ids;
        }
    }

    pub fn set_relation_widths(
        &mut self,
        relation_index: usize,
        node_id_width: u8,
        edge_index_width: u8,
    ) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].node_id_width = node_id_width;
            self.relations[relation_index].edge_index_width = edge_index_width;
        }
    }

    pub fn set_relation_encoding(&mut self, relation_index: usize, encoding_id: u8) {
        if relation_index < self.relations.len() {
            self.relations[relation_index].encoding_id = encoding_id;
        }
    }

    pub fn add_attribute_to_relation(
        &mut self,
        relation_index: usize,
        name: &str,
        type_code: u8,
        dimension: u32,
        data: Vec<u8>,
        offsets: Option<Vec<u32>>,
    ) {
        self.add_attribute_to_relation_with_meta(
            relation_index,
            name,
            type_code,
            dimension,
            0,
            0,
            data,
            offsets,
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub fn add_attribute_to_relation_with_meta(
        &mut self,
        relation_index: usize,
        name: &str,
        type_code: u8,
        dimension: u32,
        precision: u16,
        scale: u8,
        data: Vec<u8>,
        offsets: Option<Vec<u32>>,
    ) {
        let offsets_src = offsets.map(|offs| {
            let mut buf = Vec::with_capacity(offs.len() * 4);
            for v in offs {
                buf.extend_from_slice(&v.to_le_bytes());
            }
            PayloadSource::Memory(buf)
        });
        self.add_attribute_to_relation_file(
            relation_index,
            name,
            type_code,
            dimension,
            precision,
            scale,
            PayloadSource::Memory(data),
            offsets_src,
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub fn add_attribute_to_relation_file(
        &mut self,
        relation_index: usize,
        name: &str,
        type_code: u8,
        dimension: u32,
        precision: u16,
        scale: u8,
        data: PayloadSource,
        offsets: Option<PayloadSource>,
    ) {
        if relation_index < self.relations.len() {
            self.relations[relation_index]
                .attributes
                .push(AttributeField {
                    name: name.to_string(),
                    type_code,
                    dimension,
                    precision,
                    scale,
                    data,
                    offsets,
                    data_offset: 0,
                    data_bytes: 0,
                    offsets_offset: 0,
                    offsets_bytes: 0,
                });
        }
    }

    pub fn add_attribute_to_domain(
        &mut self,
        domain_id: u16,
        name: &str,
        type_code: u8,
        dimension: u32,
        data: Vec<u8>,
        offsets: Option<Vec<u32>>,
    ) {
        self.add_attribute_to_domain_with_meta(
            domain_id, name, type_code, dimension, 0, 0, data, offsets,
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub fn add_attribute_to_domain_with_meta(
        &mut self,
        domain_id: u16,
        name: &str,
        type_code: u8,
        dimension: u32,
        precision: u16,
        scale: u8,
        data: Vec<u8>,
        offsets: Option<Vec<u32>>,
    ) {
        let offsets_src = offsets.map(|offs| {
            let mut buf = Vec::with_capacity(offs.len() * 4);
            for v in offs {
                buf.extend_from_slice(&v.to_le_bytes());
            }
            PayloadSource::Memory(buf)
        });
        self.add_attribute_to_domain_file(
            domain_id,
            name,
            type_code,
            dimension,
            precision,
            scale,
            PayloadSource::Memory(data),
            offsets_src,
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub fn add_attribute_to_domain_file(
        &mut self,
        domain_id: u16,
        name: &str,
        type_code: u8,
        dimension: u32,
        precision: u16,
        scale: u8,
        data: PayloadSource,
        offsets: Option<PayloadSource>,
    ) {
        if let Some(dom) = self.domains.iter_mut().find(|d| d.domain_id == domain_id) {
            dom.attributes.push(AttributeField {
                name: name.to_string(),
                type_code,
                dimension,
                precision,
                scale,
                data,
                offsets,
                data_offset: 0,
                data_bytes: 0,
                offsets_offset: 0,
                offsets_bytes: 0,
            });
        }
    }

    fn align_buffer(buf: &mut Vec<u8>, align: usize) {
        let rem = buf.len() % align;
        if rem != 0 {
            buf.resize(buf.len() + (align - rem), 0x00);
        }
    }

    pub fn add_index(
        &mut self,
        domain_id: u16,
        relation_id: u16,
        attribute_index: u16,
        index_type: u8,
        name: &str,
        data: Vec<u8>,
    ) {
        self.add_index_with_mask(
            domain_id,
            relation_id,
            attribute_index,
            index_type,
            name,
            data,
            0,
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub fn add_index_with_mask(
        &mut self,
        domain_id: u16,
        relation_id: u16,
        attribute_index: u16,
        index_type: u8,
        name: &str,
        data: Vec<u8>,
        payload_feature_mask: u64,
    ) {
        self.indexes.push(WriterIndex {
            domain_id,
            relation_id,
            attribute_index,
            index_type,
            name: name.to_string(),
            data: PayloadSource::Memory(data),
            payload_feature_mask,
            data_offset: 0,
            data_bytes: 0,
        });
    }

    pub fn add_index_file(
        &mut self,
        domain_id: u16,
        relation_id: u16,
        attribute_index: u16,
        index_type: u8,
        name: &str,
        data: PayloadSource,
    ) {
        self.indexes.push(WriterIndex {
            domain_id,
            relation_id,
            attribute_index,
            index_type,
            name: name.to_string(),
            data,
            payload_feature_mask: 0,
            data_offset: 0,
            data_bytes: 0,
        });
    }

    /// Registers a pre-built `BuiltVamanaIndex` (`IMP_INDEX_VAMANA_ANN = 8`) in Section 2.6.
    pub fn add_built_vamana_index(&mut self, name: &str, built: crate::vamana::BuiltVamanaIndex) {
        self.add_built_vamana_index_with_relation(name, 0xFFFF, built);
    }

    /// Registers a pre-built `BuiltVamanaIndex` (`IMP_INDEX_VAMANA_ANN = 8`) bound to a relation in Section 2.6.
    /// Layout inside `idx.data` (which starts at a 128-byte aligned `idx.data_offset`):
    /// - `0..64`: `VamanaHeader`
    /// - `64..128`: zero padding
    /// - `128..128 + adj_slab.len()`: `adj_slab` (128-byte aligned!)
    /// - `quant_rel_off..quant_rel_off + quant_slab.len()`: `quant_slab` (128-byte aligned!)
    pub fn add_built_vamana_index_with_relation(
        &mut self,
        name: &str,
        relation_id: u16,
        mut built: crate::vamana::BuiltVamanaIndex,
    ) {
        // Reserve 128 bytes for header + 64B padding
        let mut blob = vec![0u8; 128];
        let adj_rel_off = 128u64;
        built.header.adj_slab_offset = adj_rel_off; // Relative offset; converted to absolute in finalize_to_writer
        built.header.adj_slab_bytes = built.adj_slab.len() as u64;
        blob.extend_from_slice(&built.adj_slab);

        if !built.quant_slab.is_empty() {
            Self::align_buffer(&mut blob, 128);
            let quant_rel_off = blob.len() as u64;
            built.header.quant_code_offset = quant_rel_off; // Relative offset; converted to absolute in finalize_to_writer
            blob.extend_from_slice(&built.quant_slab);
        } else {
            built.header.quant_code_offset = 0;
        }

        let hdr_bytes = unsafe {
            std::slice::from_raw_parts(
                &built.header as *const VamanaHeader as *const u8,
                std::mem::size_of::<VamanaHeader>(),
            )
        };
        blob[0..64].copy_from_slice(hdr_bytes);

        self.add_index(
            built.header.domain_id,
            relation_id,
            built.header.vec_attr_id,
            IMP_INDEX_VAMANA_ANN,
            name,
            blob,
        );
    }

    /// Builds and registers an `IMP_INDEX_VAMANA_ANN` (`8`) index from an existing domain Float32 vector attribute.
    pub fn add_vamana_index(
        &mut self,
        domain_id: u16,
        attr_name: &str,
        index_name: &str,
        cfg: &crate::vamana::VamanaBuildConfig,
    ) -> Result<(), String> {
        let mut found_attr: Option<(u16, u16, u32, Vec<f32>)> = None;

        // Pass 0: Search Spec v0.10.0 inline domain attributes first (relation_id = 0xFFFF)
        if let Some(dom) = self.domains.iter().find(|d| d.domain_id == domain_id) {
            for (a_idx, attr) in dom.attributes.iter().enumerate() {
                if attr.name == attr_name {
                    let base_t = attr.type_code & IMPULSE_TYPE_MASK;
                    if base_t != 6 {
                        return Err(format!(
                            "Attribute '{}' on domain {} is not Float32 (type_code=0x{:02X})",
                            attr_name, domain_id, attr.type_code
                        ));
                    }
                    let raw_owned = attr.data.read_all_bytes()?;
                    let mut raw_slice: &[u8] = &raw_owned;
                    if (attr.type_code & IMPULSE_NULLABLE_FLAG) != 0 {
                        let bm = align_128(dom.node_count.div_ceil(64) * 8) as usize;
                        if raw_slice.len() < bm {
                            return Err(format!(
                                "Nullable attribute '{}' byte length {} smaller than bitmap {}",
                                attr_name,
                                raw_slice.len(),
                                bm
                            ));
                        }
                        raw_slice = &raw_slice[bm..];
                    }
                    if !raw_slice.len().is_multiple_of(4) {
                        return Err(format!(
                            "Attribute '{}' byte length {} is not a multiple of 4",
                            attr_name,
                            raw_slice.len()
                        ));
                    }
                    let mut vecs = Vec::with_capacity(raw_slice.len() / 4);
                    for &chunk in raw_slice.as_chunks::<4>().0 {
                        vecs.push(f32::from_le_bytes(chunk));
                    }
                    found_attr = Some((0xFFFF, a_idx as u16, attr.dimension.max(1), vecs));
                    break;
                }
            }
        }

        if found_attr.is_none() {
            for rel in &self.relations {
                if rel.src_domain_id == domain_id {
                    for (a_idx, attr) in rel.attributes.iter().enumerate() {
                        if attr.name == attr_name {
                            let base_t = attr.type_code & IMPULSE_TYPE_MASK;
                            if base_t != 6 {
                                return Err(format!(
                                    "Attribute '{}' on domain {} is not Float32 (type_code=0x{:02X})",
                                    attr_name, domain_id, attr.type_code
                                ));
                            }
                            let raw_owned = attr.data.read_all_bytes()?;
                            let raw_slice: &[u8] = &raw_owned;
                            if !raw_slice.len().is_multiple_of(4) {
                                return Err(format!(
                                    "Attribute '{}' byte length {} is not a multiple of 4",
                                    attr_name,
                                    raw_slice.len()
                                ));
                            }
                            let mut vecs = Vec::with_capacity(raw_slice.len() / 4);
                            for &chunk in raw_slice.as_chunks::<4>().0 {
                                vecs.push(f32::from_le_bytes(chunk));
                            }
                            found_attr =
                                Some((rel.relation_id, a_idx as u16, attr.dimension.max(1), vecs));
                            break;
                        }
                    }
                }
                if found_attr.is_some() {
                    break;
                }
            }
        }

        let (found_rel_id, vec_attr_id, dim, vectors) = found_attr.ok_or_else(|| {
            format!(
                "Vector attribute '{}' not found on domain {}",
                attr_name, domain_id
            )
        })?;
        let d = dim as usize;
        let n = vectors.len().checked_div(d).unwrap_or(0);
        let built = crate::vamana::build_vamana_index(domain_id, vec_attr_id, &vectors, n, d, cfg)?;
        self.add_built_vamana_index_with_relation(index_name, found_rel_id, built);
        Ok(())
    }

    pub fn finalize_to_writer(&mut self, writer: &mut impl Write) -> Result<(), ImpulseError> {
        // Sort relations primary by src_domain_id, secondary by tgt_domain_id
        self.relations.sort_by(|a, b| {
            a.src_domain_id
                .cmp(&b.src_domain_id)
                .then_with(|| a.tgt_domain_id.cmp(&b.tgt_domain_id))
        });
        let mut old_to_new_rel_id = std::collections::HashMap::new();
        for (idx, rel) in self.relations.iter_mut().enumerate() {
            let old_id = rel.relation_id;
            let new_id = idx as u16;
            rel.relation_id = new_id;
            old_to_new_rel_id.insert(old_id, new_id);
        }

        // Remap relation_id on registered secondary/Vamana indices and virtual relation components
        for idx in &mut self.indexes {
            if idx.relation_id != 0xFFFF {
                if let Some(&new_id) = old_to_new_rel_id.get(&idx.relation_id) {
                    idx.relation_id = new_id;
                }
            }
        }
        for rel in &mut self.relations {
            for cid in &mut rel.virtual_component_ids {
                if let Some(&new_id) = old_to_new_rel_id.get(cid) {
                    *cid = new_id;
                }
            }
        }

        // Infer domain node_count when 0 from outgoing/incoming relations or domain attributes
        for dom in &mut self.domains {
            if dom.node_count == 0 {
                let mut inferred = 0u64;
                for rel in &self.relations {
                    if (rel.section_features & IMP_REL_FEATURE_VIRTUAL) != 0 {
                        continue;
                    }
                    if rel.src_domain_id == dom.domain_id {
                        let out_count = if rel.streaming_files.is_some() {
                            rel.node_count
                        } else if rel.coo_src_indices.is_none() && rel.row_offsets.len() > 1 {
                            (rel.row_offsets.len() - 1) as u64
                        } else {
                            rel.node_count
                        };
                        inferred = inferred.max(out_count);
                    }
                    if rel.tgt_domain_id == dom.domain_id && rel.streaming_files.is_none() {
                        let sentinel = if rel.node_id_width == 2 {
                            0xFFFFu32
                        } else {
                            u32::MAX
                        };
                        if let Some(max_tgt) = rel
                            .col_indices
                            .iter()
                            .copied()
                            .filter(|&v| v != sentinel)
                            .max()
                        {
                            inferred = inferred.max((max_tgt as u64) + 1);
                        }
                    }
                }
                if inferred == 0 {
                    for attr in &dom.attributes {
                        if let Some(ref offs) = attr.offsets {
                            if offs.len() >= 4 {
                                inferred = inferred.max((offs.len() / 4) - 1);
                            }
                        } else if (attr.type_code & IMPULSE_NULLABLE_FLAG) == 0 {
                            if let Some(bt) = BaseDataType::from_u8(attr.type_code) {
                                let stride = (bt.element_byte_size()
                                    * (attr.dimension.max(1) as usize))
                                    as u64;
                                if let Some(count) = attr.data.len().checked_div(stride) {
                                    inferred = inferred.max(count);
                                }
                            }
                        }
                    }
                }
                dom.node_count = inferred;
            }
        }

        // 1. Build Shared String Table & Pool Blob
        let mut string_pool = vec![0u8]; // Offset 0 = empty string ""
        let mut string_map = std::collections::HashMap::new();
        string_map.insert(String::new(), 0u32);

        let mut get_or_add_string = |s: &str| -> u32 {
            if s.is_empty() {
                return 0;
            }
            if let Some(&off) = string_map.get(s) {
                return off;
            }
            let off = string_pool.len() as u32;
            string_pool.extend_from_slice(s.as_bytes());
            string_pool.push(0); // Null terminator
            string_map.insert(s.to_string(), off);
            off
        };

        let domain_name_offsets: Vec<u32> = self
            .domains
            .iter()
            .map(|d| get_or_add_string(&d.name))
            .collect();
        let mut dom_attr_name_offsets: Vec<Vec<u32>> = Vec::new();
        for dom in &self.domains {
            let mut a_offs = Vec::with_capacity(dom.attributes.len());
            for attr in &dom.attributes {
                a_offs.push(get_or_add_string(&attr.name));
            }
            dom_attr_name_offsets.push(a_offs);
        }

        let rel_name_offsets: Vec<u32> = self
            .relations
            .iter()
            .map(|r| get_or_add_string(&r.name))
            .collect();

        let mut attr_name_offsets: Vec<Vec<u32>> = Vec::new();
        for rel in &self.relations {
            let mut a_offs = Vec::with_capacity(rel.attributes.len());
            for attr in &rel.attributes {
                a_offs.push(get_or_add_string(&attr.name));
            }
            attr_name_offsets.push(a_offs);
        }

        let index_name_offsets: Vec<u32> = self
            .indexes
            .iter()
            .map(|i| get_or_add_string(&i.name))
            .collect();

        // Compute exact Section 2 Directory Table byte length prior to 4KB page padding
        let emit_vm = self.relations.iter().any(|r| {
            r.include_coo
                || r.streaming_files
                    .as_ref()
                    .is_some_and(|sf| sf.csc_edge_ids.is_some())
                || (r.include_csc
                    && r.csc_override.is_none()
                    && r.edge_count > 0
                    && !r.attributes.is_empty())
        }) || self.domains.iter().any(|d| d.dense_id_width != 0);
        let target_version = if emit_vm {
            IMPULSE_VERSION_V011
        } else {
            IMPULSE_VERSION_PACKED
        };
        let rel_entry_size = if emit_vm {
            std::mem::size_of::<RelationDirectoryEntryV011>()
        } else {
            std::mem::size_of::<RelationDirectoryEntry>()
        };

        let mut dir_len = align_128((4 + string_pool.len()) as u64) as usize;
        for dom in &self.domains {
            dir_len += std::mem::size_of::<DomainCatalogEntry>()
                + dom.attributes.len() * std::mem::size_of::<AttributeDescriptor>();
        }
        dir_len = align_128(dir_len as u64) as usize;
        for rel in &self.relations {
            dir_len +=
                rel_entry_size + rel.attributes.len() * std::mem::size_of::<AttributeDescriptor>();
        }
        dir_len = align_128(dir_len as u64) as usize;
        dir_len += self.indexes.len() * std::mem::size_of::<IndexDirectoryEntry>();

        let aligned_dir_table_len = align_4k(dir_len as u64) as usize;
        let payload_base_offset = IMPULSE_DEFAULT_DATA_OFFSET as u64 + aligned_dir_table_len as u64;

        // 2. Pass 1 — Layout Computation (O(1) offset arithmetic, zero full-file buffering)
        let mut cursor: u64 = payload_base_offset;

        // 2a. Node Domain Attribute Blocks (Spec v0.10.0 §3.2 / §4.3)
        for dom in &mut self.domains {
            if dom.attributes.is_empty() {
                continue;
            }
            cursor = align_4k(cursor);
            for attr in &mut dom.attributes {
                cursor = align_128(cursor);
                attr.data_offset = cursor;
                attr.data_bytes = attr.data.len();
                cursor += attr.data_bytes;

                if let Some(ref offs) = attr.offsets {
                    cursor = align_128(cursor);
                    attr.offsets_offset = cursor;
                    attr.offsets_bytes = offs.len();
                    cursor += attr.offsets_bytes;
                } else {
                    attr.offsets_offset = 0;
                    attr.offsets_bytes = 0;
                }
            }
        }

        // Helper map for domain counts & widths when building in-memory CSC/COO
        let dom_counts: std::collections::HashMap<u16, u64> = self
            .domains
            .iter()
            .map(|d| (d.domain_id, d.node_count))
            .collect();
        let dom_widths: std::collections::HashMap<u16, u8> = self
            .domains
            .iter()
            .map(|d| (d.domain_id, d.dense_id_width))
            .collect();

        // 2b. Relation Blocks (Pass 1)
        let mut prepared_rels: Vec<PreparedRelationData> = Vec::with_capacity(self.relations.len());
        for rel in &mut self.relations {
            let is_virtual = (rel.section_features & IMP_REL_FEATURE_VIRTUAL) != 0;
            if is_virtual {
                rel.csr_row_off_offset = 0;
                rel.csr_row_off_bytes = 0;
                rel.csc_row_off_offset = 0;
                rel.csc_row_off_bytes = 0;
                rel.csc_col_idx_offset = 0;
                rel.csc_col_idx_bytes = 0;
                rel.csc_edge_id_offset = 0;
                rel.coo_src_offset = 0;
                rel.coo_src_bytes = 0;
                rel.coo_tgt_offset = 0;
                rel.coo_tgt_bytes = 0;
                if rel.virtual_component_ids.len() > 10 {
                    cursor = align_128(cursor);
                    rel.csr_col_idx_offset = cursor;
                    rel.csr_col_idx_bytes = (rel.virtual_component_ids.len() * 2) as u64;
                    cursor += rel.csr_col_idx_bytes;
                } else {
                    rel.csr_col_idx_offset = 0;
                    rel.csr_col_idx_bytes = 0;
                }
                prepared_rels.push(PreparedRelationData::default());
                continue;
            }

            cursor = align_4k(cursor);
            let mut prep = PreparedRelationData::default();

            if let Some(ref sf) = rel.streaming_files {
                // Streaming relation: use file/source lengths directly without in-memory validation or CSC synthesis
                if rel.include_csr {
                    if let (Some(ref csr_row), Some(ref csr_col)) =
                        (&sf.csr_row_off, &sf.csr_col_idx)
                    {
                        cursor = align_128(cursor);
                        rel.csr_row_off_offset = cursor;
                        rel.csr_row_off_bytes = csr_row.len();
                        cursor += rel.csr_row_off_bytes;

                        cursor = align_128(cursor);
                        rel.csr_col_idx_offset = cursor;
                        rel.csr_col_idx_bytes = csr_col.len();
                        cursor += rel.csr_col_idx_bytes;

                        // Stream-detect CSR_SORTED, NO_SELF_LOOPS, and SYMMETRIC in O(chunk) RAM
                        let row_w: usize = if rel.edge_index_width == 8 { 8 } else { 4 };
                        let col_w: usize = match rel.node_id_width {
                            2 => 2,
                            8 => 8,
                            _ => 4,
                        };
                        let n_offsets = (csr_row.len() as usize) / row_w;
                        if n_offsets >= 2 {
                            let num_rows = n_offsets - 1;
                            let mut r_row = csr_row.open_reader()?;
                            let mut r_col = csr_col.open_reader()?;
                            let mut rbuf = [0u8; 8];
                            let mut cbuf = [0u8; 8];
                            let read_off =
                                |rdr: &mut Box<dyn Read + '_>,
                                 buf: &mut [u8; 8]|
                                 -> Result<u64, ImpulseError> {
                                    rdr.read_exact(&mut buf[..row_w])
                                        .map_err(|_| ImpulseError::IoFailure)?;
                                    Ok(if row_w == 8 {
                                        u64::from_le_bytes(*buf)
                                    } else {
                                        u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]) as u64
                                    })
                                };
                            let read_tgt =
                                |rdr: &mut Box<dyn Read + '_>,
                                 buf: &mut [u8; 8]|
                                 -> Result<u64, ImpulseError> {
                                    rdr.read_exact(&mut buf[..col_w])
                                        .map_err(|_| ImpulseError::IoFailure)?;
                                    Ok(match col_w {
                                        2 => u16::from_le_bytes([buf[0], buf[1]]) as u64,
                                        8 => u64::from_le_bytes(*buf),
                                        _ => u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]])
                                            as u64,
                                    })
                                };
                            let mut sorted_unique = true;
                            let mut no_self = rel.src_domain_id == rel.tgt_domain_id;
                            let mut prev_off = read_off(&mut r_row, &mut rbuf)?;
                            let total_col_elems = (csr_col.len() as usize) / col_w;
                            let mut consumed_cols: u64 = 0;
                            if prev_off == 0 {
                                for u in 0..num_rows {
                                    let next_off = read_off(&mut r_row, &mut rbuf)?;
                                    if next_off < prev_off || (next_off as usize) > total_col_elems
                                    {
                                        sorted_unique = false;
                                        no_self = false;
                                        break;
                                    }
                                    let deg = next_off - prev_off;
                                    let mut prev_v: u64 = 0;
                                    for j in 0..deg {
                                        let v = read_tgt(&mut r_col, &mut cbuf)?;
                                        consumed_cols += 1;
                                        if j > 0 && v <= prev_v {
                                            sorted_unique = false;
                                        }
                                        if no_self && v == u as u64 {
                                            no_self = false;
                                        }
                                        prev_v = v;
                                    }
                                    prev_off = next_off;
                                }
                            } else {
                                sorted_unique = false;
                                no_self = false;
                            }
                            let _ = consumed_cols;
                            if sorted_unique {
                                rel.section_features |= IMPULSE_SECTION_FEAT_CSR_SORTED;
                            }
                            if no_self {
                                rel.section_features |= IMPULSE_SECTION_FEAT_NO_SELF_LOOPS;
                            }
                            if sorted_unique
                                && rel.src_domain_id == rel.tgt_domain_id
                                && rel.include_csc
                            {
                                if let (Some(ref csc_row), Some(ref csc_col)) =
                                    (&sf.csc_row_off, &sf.csc_col_idx)
                                {
                                    if !csc_row.is_empty()
                                        && csr_row.bytes_equal(csc_row)?
                                        && csr_col.bytes_equal(csc_col)?
                                    {
                                        rel.section_features |= IMPULSE_SECTION_FEAT_SYMMETRIC;
                                    }
                                }
                            }
                        }
                    } else {
                        rel.csr_row_off_offset = 0;
                        rel.csr_row_off_bytes = 0;
                        rel.csr_col_idx_offset = 0;
                        rel.csr_col_idx_bytes = 0;
                    }
                } else {
                    rel.csr_row_off_offset = 0;
                    rel.csr_row_off_bytes = 0;
                    rel.csr_col_idx_offset = 0;
                    rel.csr_col_idx_bytes = 0;
                }

                if rel.include_csc {
                    if let (Some(ref csc_row), Some(ref csc_col)) =
                        (&sf.csc_row_off, &sf.csc_col_idx)
                    {
                        if csc_row.is_empty() {
                            rel.csc_row_off_offset = 0;
                            rel.csc_row_off_bytes = 0;
                        } else {
                            cursor = align_128(cursor);
                            rel.csc_row_off_offset = cursor;
                            rel.csc_row_off_bytes = csc_row.len();
                            cursor += rel.csc_row_off_bytes;
                        }

                        cursor = align_128(cursor);
                        rel.csc_col_idx_offset = cursor;
                        rel.csc_col_idx_bytes = csc_col.len();
                        cursor += rel.csc_col_idx_bytes;

                        if emit_vm {
                            if let Some(ref csc_eid) = sf.csc_edge_ids {
                                if !csc_eid.is_empty() {
                                    cursor = align_128(cursor);
                                    rel.csc_edge_id_offset = cursor;
                                    cursor += csc_eid.len();
                                } else {
                                    rel.csc_edge_id_offset = 0;
                                }
                            } else {
                                rel.csc_edge_id_offset = 0;
                            }
                        } else {
                            rel.csc_edge_id_offset = 0;
                        }
                    } else {
                        rel.csc_row_off_offset = 0;
                        rel.csc_row_off_bytes = 0;
                        rel.csc_col_idx_offset = 0;
                        rel.csc_col_idx_bytes = 0;
                        rel.csc_edge_id_offset = 0;
                    }
                } else {
                    rel.csc_row_off_offset = 0;
                    rel.csc_row_off_bytes = 0;
                    rel.csc_col_idx_offset = 0;
                    rel.csc_col_idx_bytes = 0;
                    rel.csc_edge_id_offset = 0;
                }

                if rel.include_coo {
                    if let (Some(ref coo_s), Some(ref coo_t)) = (&sf.coo_src, &sf.coo_tgt) {
                        if !coo_s.is_empty() {
                            cursor = align_128(cursor);
                            rel.coo_src_offset = cursor;
                            rel.coo_src_bytes = coo_s.len();
                            cursor += rel.coo_src_bytes;

                            cursor = align_128(cursor);
                            rel.coo_tgt_offset = cursor;
                            rel.coo_tgt_bytes = coo_t.len();
                            cursor += rel.coo_tgt_bytes;
                        } else {
                            rel.coo_src_offset = 0;
                            rel.coo_src_bytes = 0;
                            rel.coo_tgt_offset = 0;
                            rel.coo_tgt_bytes = 0;
                        }
                    } else {
                        rel.coo_src_offset = 0;
                        rel.coo_src_bytes = 0;
                        rel.coo_tgt_offset = 0;
                        rel.coo_tgt_bytes = 0;
                    }
                } else {
                    rel.coo_src_offset = 0;
                    rel.coo_src_bytes = 0;
                    rel.coo_tgt_offset = 0;
                    rel.coo_tgt_bytes = 0;
                }
            } else {
                // In-memory relation
                let card = rel.section_features & IMP_REL_CARDINALITY_MASK;
                let want_flat_fwd = rel.encoding_id != 3
                    && (rel.row_offsets.is_empty()
                        || card == IMP_REL_CARDINALITY_M_1
                        || card == IMP_REL_CARDINALITY_1_1);
                let want_flat_rev = rel.encoding_id != 3
                    && (card == IMP_REL_CARDINALITY_1_M || card == IMP_REL_CARDINALITY_1_1);

                if let Some(ref coo_srcs) = rel.coo_src_indices {
                    // Explicit raw COO [E, 2] override: csr_row_off = source u32[E], csr_col_idx = target u16/u32[E]
                    cursor = align_128(cursor);
                    rel.csr_row_off_offset = cursor;
                    rel.csr_row_off_bytes = (coo_srcs.len() * 4) as u64;
                    cursor += rel.csr_row_off_bytes;

                    cursor = align_128(cursor);
                    rel.csr_col_idx_offset = cursor;
                    let col_w: u64 = if rel.node_id_width == 2 { 2 } else { 4 };
                    rel.csr_col_idx_bytes = (rel.col_indices.len() as u64) * col_w;
                    cursor += rel.csr_col_idx_bytes;
                } else if want_flat_fwd {
                    rel.csr_row_off_offset = 0;
                    rel.csr_row_off_bytes = 0;
                    let sentinel = if rel.node_id_width == 2 {
                        0xFFFFu32
                    } else {
                        u32::MAX
                    };
                    let src_n = rel.node_count as usize;
                    let flat_targets: Vec<u32> = if rel.row_offsets.is_empty() {
                        let mut v = rel.col_indices.clone();
                        if v.len() < src_n {
                            v.resize(src_n, sentinel);
                        }
                        v
                    } else {
                        let mut flat = vec![sentinel; src_n];
                        let max_u = src_n.min(rel.row_offsets.len().saturating_sub(1));
                        for (u, slot) in flat.iter_mut().enumerate().take(max_u) {
                            let s = rel.row_offsets[u] as usize;
                            let e = (rel.row_offsets[u + 1] as usize).min(rel.col_indices.len());
                            if e > s {
                                *slot = rel.col_indices[s];
                            }
                        }
                        flat
                    };

                    cursor = align_128(cursor);
                    rel.csr_col_idx_offset = cursor;
                    let col_w: u64 = if rel.node_id_width == 2 { 2 } else { 4 };
                    rel.csr_col_idx_bytes = (flat_targets.len() as u64) * col_w;
                    cursor += rel.csr_col_idx_bytes;
                    prep.flat_targets = Some(flat_targets);
                } else if rel.include_csr {
                    // Standard CSR
                    let mut sorted_unique = !rel.row_offsets.is_empty();
                    let mut no_self =
                        rel.src_domain_id == rel.tgt_domain_id && !rel.row_offsets.is_empty();
                    let num_rows = rel.row_offsets.len().saturating_sub(1);
                    for u in 0..num_rows {
                        let s = rel.row_offsets[u] as usize;
                        let e = rel.row_offsets[u + 1] as usize;
                        if s > e || e > rel.col_indices.len() {
                            return Err(ImpulseError::InvalidArgument);
                        }
                        let mut prev: u32 = 0;
                        let mut has_prev = false;
                        for &v in &rel.col_indices[s..e] {
                            if has_prev && v <= prev {
                                sorted_unique = false;
                            }
                            if no_self && v as usize == u {
                                no_self = false;
                            }
                            prev = v;
                            has_prev = true;
                        }
                    }
                    if sorted_unique {
                        rel.section_features |= IMPULSE_SECTION_FEAT_CSR_SORTED;
                    }
                    if no_self {
                        rel.section_features |= IMPULSE_SECTION_FEAT_NO_SELF_LOOPS;
                    }
                    cursor = align_128(cursor);
                    rel.csr_row_off_offset = cursor;
                    let row_w: u64 = if rel.edge_index_width == 8 { 8 } else { 4 };
                    rel.csr_row_off_bytes = (rel.row_offsets.len() as u64) * row_w;
                    cursor += rel.csr_row_off_bytes;

                    cursor = align_128(cursor);
                    rel.csr_col_idx_offset = cursor;
                    let col_w: u64 = match rel.node_id_width {
                        2 => 2,
                        8 => 8,
                        _ => 4,
                    };
                    rel.csr_col_idx_bytes = (rel.col_indices.len() as u64) * col_w;
                    cursor += rel.csr_col_idx_bytes;
                } else {
                    rel.csr_row_off_offset = 0;
                    rel.csr_row_off_bytes = 0;
                    rel.csr_col_idx_offset = 0;
                    rel.csr_col_idx_bytes = 0;
                }

                // CSC Arrays (if enabled)
                if rel.include_csc {
                    let sentinel = if rel.node_id_width == 2 {
                        0xFFFFu32
                    } else {
                        u32::MAX
                    };
                    let tgt_node_count = dom_counts
                        .get(&rel.tgt_domain_id)
                        .copied()
                        .filter(|&c| c > 0)
                        .unwrap_or_else(|| {
                            rel.col_indices
                                .iter()
                                .copied()
                                .filter(|&m| m != sentinel)
                                .max()
                                .map(|m| (m as u64) + 1)
                                .unwrap_or(rel.node_count)
                        }) as usize;

                    let (csc_row_offsets, csc_col_indices, csc_edge_ids) =
                        if let Some((ref c_rows, ref c_cols)) = rel.csc_override {
                            (c_rows.clone(), c_cols.clone(), Vec::new())
                        } else {
                            // Collect directed pairs (u, v) from forward representation
                            let mut pairs: Vec<(u32, u32)> =
                                Vec::with_capacity(rel.edge_count as usize);
                            if let Some(ref srcs) = rel.coo_src_indices {
                                for (&u, &v) in srcs.iter().zip(rel.col_indices.iter()) {
                                    pairs.push((u, v));
                                }
                            } else if rel.row_offsets.is_empty() {
                                for (u, &v) in rel.col_indices.iter().enumerate() {
                                    if v != sentinel {
                                        pairs.push((u as u32, v));
                                    }
                                }
                            } else {
                                let src_n = if rel.node_count > 0 {
                                    rel.node_count as usize
                                } else {
                                    rel.row_offsets.len().saturating_sub(1)
                                };
                                let max_u = src_n.min(rel.row_offsets.len().saturating_sub(1));
                                let num_edges = rel.col_indices.len();
                                for u in 0..max_u {
                                    let start = rel.row_offsets[u] as usize;
                                    let end = rel.row_offsets[u + 1] as usize;
                                    if start > end || end > num_edges {
                                        return Err(ImpulseError::InvalidArgument);
                                    }
                                    for &v in &rel.col_indices[start..end] {
                                        pairs.push((u as u32, v));
                                    }
                                }
                            }

                            if want_flat_rev {
                                let mut flat_rev = vec![sentinel; tgt_node_count];
                                for &(u, v) in &pairs {
                                    let v_idx = v as usize;
                                    if v_idx < tgt_node_count && flat_rev[v_idx] == sentinel {
                                        flat_rev[v_idx] = u;
                                    }
                                }
                                (Vec::new(), flat_rev, Vec::new())
                            } else {
                                if pairs.len() > u32::MAX as usize {
                                    return Err(ImpulseError::BufferOverflow);
                                }
                                let mut c_row = vec![0u32; tgt_node_count + 1];
                                for &(_u, v) in &pairs {
                                    let v_idx = v as usize;
                                    if v_idx < tgt_node_count {
                                        c_row[v_idx + 1] += 1;
                                    }
                                }
                                for v in 0..tgt_node_count {
                                    c_row[v + 1] += c_row[v];
                                }
                                let mut write_heads = c_row.clone();
                                let mut c_col = vec![0u32; pairs.len()];
                                let mut c_eid = vec![0u32; pairs.len()];
                                for (e_idx, &(u, v)) in pairs.iter().enumerate() {
                                    let v_idx = v as usize;
                                    if v_idx < tgt_node_count {
                                        let pos = write_heads[v_idx] as usize;
                                        if pos < c_col.len() {
                                            c_col[pos] = u;
                                            c_eid[pos] = e_idx as u32;
                                        }
                                        write_heads[v_idx] += 1;
                                    }
                                }
                                (c_row, c_col, c_eid)
                            }
                        };

                    if rel.include_csr
                        && rel.src_domain_id == rel.tgt_domain_id
                        && (rel.section_features & IMPULSE_SECTION_FEAT_CSR_SORTED) != 0
                        && !csc_row_offsets.is_empty()
                        && csc_row_offsets == rel.row_offsets
                        && csc_col_indices == rel.col_indices
                    {
                        rel.section_features |= IMPULSE_SECTION_FEAT_SYMMETRIC;
                    }

                    let row_w: u64 = if rel.edge_index_width == 8 { 8 } else { 4 };
                    if csc_row_offsets.is_empty() {
                        rel.csc_row_off_offset = 0;
                        rel.csc_row_off_bytes = 0;
                    } else {
                        cursor = align_128(cursor);
                        rel.csc_row_off_offset = cursor;
                        rel.csc_row_off_bytes = (csc_row_offsets.len() as u64) * row_w;
                        cursor += rel.csc_row_off_bytes;
                    }

                    let csc_src_w = dom_widths
                        .get(&rel.src_domain_id)
                        .copied()
                        .filter(|&w| w == 2 || w == 4 || w == 8)
                        .unwrap_or(rel.node_id_width);
                    let csc_col_w: u64 = match csc_src_w {
                        2 => 2,
                        8 => 8,
                        _ => 4,
                    };
                    cursor = align_128(cursor);
                    rel.csc_col_idx_offset = cursor;
                    rel.csc_col_idx_bytes = (csc_col_indices.len() as u64) * csc_col_w;
                    cursor += rel.csc_col_idx_bytes;

                    if emit_vm && !csc_edge_ids.is_empty() {
                        cursor = align_128(cursor);
                        rel.csc_edge_id_offset = cursor;
                        cursor += (csc_edge_ids.len() as u64) * row_w;
                    } else {
                        rel.csc_edge_id_offset = 0;
                    }

                    prep.csc = Some(PreparedCsc {
                        row_offsets: csc_row_offsets,
                        col_indices: csc_col_indices,
                        edge_ids: csc_edge_ids,
                        src_width: csc_src_w,
                    });
                } else {
                    rel.csc_row_off_offset = 0;
                    rel.csc_row_off_bytes = 0;
                    rel.csc_col_idx_offset = 0;
                    rel.csc_col_idx_bytes = 0;
                    rel.csc_edge_id_offset = 0;
                }

                // Dedicated v0.11 COO arrays if requested
                if rel.include_coo {
                    let mut coo_srcs: Vec<u32> = Vec::with_capacity(rel.edge_count as usize);
                    let mut coo_tgts: Vec<u32> = Vec::with_capacity(rel.edge_count as usize);
                    if let Some(ref srcs) = rel.coo_src_indices {
                        coo_srcs.extend_from_slice(srcs);
                        coo_tgts.extend_from_slice(&rel.col_indices);
                    } else if rel.row_offsets.len() > 1 {
                        let n_src = rel.row_offsets.len() - 1;
                        for u in 0..n_src {
                            let s = rel.row_offsets[u] as usize;
                            let e = rel.row_offsets[u + 1] as usize;
                            for &v in &rel.col_indices[s..e.min(rel.col_indices.len())] {
                                coo_srcs.push(u as u32);
                                coo_tgts.push(v);
                            }
                        }
                    }
                    let src_w = dom_widths
                        .get(&rel.src_domain_id)
                        .copied()
                        .filter(|&w| w == 2 || w == 4 || w == 8)
                        .unwrap_or(rel.node_id_width);
                    let tgt_w = dom_widths
                        .get(&rel.tgt_domain_id)
                        .copied()
                        .filter(|&w| w == 2 || w == 4 || w == 8)
                        .unwrap_or(rel.node_id_width);
                    if !coo_srcs.is_empty() {
                        let sw: u64 = match src_w {
                            2 => 2,
                            8 => 8,
                            _ => 4,
                        };
                        let tw: u64 = match tgt_w {
                            2 => 2,
                            8 => 8,
                            _ => 4,
                        };
                        cursor = align_128(cursor);
                        rel.coo_src_offset = cursor;
                        rel.coo_src_bytes = (coo_srcs.len() as u64) * sw;
                        cursor += rel.coo_src_bytes;

                        cursor = align_128(cursor);
                        rel.coo_tgt_offset = cursor;
                        rel.coo_tgt_bytes = (coo_tgts.len() as u64) * tw;
                        cursor += rel.coo_tgt_bytes;

                        prep.coo = Some(PreparedCoo {
                            srcs: coo_srcs,
                            tgts: coo_tgts,
                            src_width: src_w,
                            tgt_width: tgt_w,
                        });
                    } else {
                        rel.coo_src_offset = 0;
                        rel.coo_src_bytes = 0;
                        rel.coo_tgt_offset = 0;
                        rel.coo_tgt_bytes = 0;
                    }
                } else {
                    rel.coo_src_offset = 0;
                    rel.coo_src_bytes = 0;
                    rel.coo_tgt_offset = 0;
                    rel.coo_tgt_bytes = 0;
                }
            }

            // Edge Attributes (common to streaming & in-memory relations)
            for attr in &mut rel.attributes {
                cursor = align_128(cursor);
                attr.data_offset = cursor;
                attr.data_bytes = attr.data.len();
                cursor += attr.data_bytes;

                if let Some(ref offs) = attr.offsets {
                    cursor = align_128(cursor);
                    attr.offsets_offset = cursor;
                    attr.offsets_bytes = offs.len();
                    cursor += attr.offsets_bytes;
                } else {
                    attr.offsets_offset = 0;
                    attr.offsets_bytes = 0;
                }
            }

            prepared_rels.push(prep);
        }

        // 2c. Index Blocks (Pass 1)
        for idx in &mut self.indexes {
            cursor = align_128(cursor);
            idx.data_offset = cursor;
            if idx.index_type == IMP_INDEX_VAMANA_ANN {
                if let PayloadSource::Memory(ref mut bytes) = idx.data {
                    if bytes.len() >= 64 {
                        let rel_adj = u64::from_le_bytes(bytes[40..48].try_into().unwrap());
                        let abs_adj = if rel_adj == 0 {
                            idx.data_offset + 128
                        } else if rel_adj < idx.data_offset {
                            idx.data_offset + rel_adj
                        } else {
                            rel_adj
                        };
                        bytes[40..48].copy_from_slice(&abs_adj.to_le_bytes());

                        let rel_quant = u64::from_le_bytes(bytes[56..64].try_into().unwrap());
                        if rel_quant > 0 {
                            let abs_quant = if rel_quant < idx.data_offset {
                                idx.data_offset + rel_quant
                            } else {
                                rel_quant
                            };
                            bytes[56..64].copy_from_slice(&abs_quant.to_le_bytes());
                        }
                    }
                }
            }
            idx.data_bytes = idx.data.len();
            cursor += idx.data_bytes;
        }

        let payload_end_offset = cursor;

        // 3. Serialize Section 2 Directory Table with finalized payload offsets
        let mut dir_table_bytes = Vec::with_capacity(aligned_dir_table_len);

        let str_pool_len = string_pool.len() as u32;
        dir_table_bytes.extend_from_slice(&str_pool_len.to_le_bytes());
        dir_table_bytes.extend_from_slice(&string_pool);
        Self::align_buffer(&mut dir_table_bytes, 128);

        // 3a. Domain Catalog Entries (32B) + Inline Node Domain AttributeDescriptors (44B)
        for (d_idx, dom) in self.domains.iter().enumerate() {
            let dom_entry = DomainCatalogEntry {
                domain_id: dom.domain_id,
                key_type: dom.key_type as u8,
                reserved: if emit_vm { dom.dense_id_width } else { 0 },
                name_offset: domain_name_offsets[d_idx],
                node_count: dom.node_count,
                attr_count: dom.attributes.len() as u16,
                key_attr_index: dom.key_attr_index,
                reserved2: [0u8; 12],
            };
            let entry_bytes = unsafe {
                std::slice::from_raw_parts(
                    &dom_entry as *const DomainCatalogEntry as *const u8,
                    std::mem::size_of::<DomainCatalogEntry>(),
                )
            };
            dir_table_bytes.extend_from_slice(entry_bytes);

            for (a_idx, attr) in dom.attributes.iter().enumerate() {
                let attr_desc = AttributeDescriptor {
                    name_offset: dom_attr_name_offsets[d_idx][a_idx],
                    type_code: attr.type_code,
                    reserved1: attr.scale,
                    reserved2: attr.precision,
                    dimension: attr.dimension,
                    data_offset: attr.data_offset,
                    data_bytes: attr.data_bytes,
                    offsets_offset: attr.offsets_offset,
                    offsets_bytes: attr.offsets_bytes,
                };
                let desc_bytes = unsafe {
                    std::slice::from_raw_parts(
                        &attr_desc as *const AttributeDescriptor as *const u8,
                        std::mem::size_of::<AttributeDescriptor>(),
                    )
                };
                dir_table_bytes.extend_from_slice(desc_bytes);
            }
        }

        Self::align_buffer(&mut dir_table_bytes, 128);

        // 3b. Relation Directory Table entries (128B) + Inline Edge AttributeDescriptors (44B)
        for (rel_idx, rel) in self.relations.iter().enumerate() {
            let rel_name_off = rel_name_offsets[rel_idx];
            let mut sec_features: u64 = rel.section_features;
            let is_virtual = (sec_features & IMP_REL_FEATURE_VIRTUAL) != 0;
            if !is_virtual
                && (rel.csc_row_off_offset > 0 || rel.csc_col_idx_offset > 0 || rel.include_csc)
            {
                sec_features |= IMPULSE_SECTION_FEAT_INCLUDE_CSC;
            }
            if !is_virtual && rel.csc_edge_id_offset > 0 {
                sec_features |= IMPULSE_SECTION_FEAT_CSC_EDGE_IDS;
            }
            if !is_virtual && (rel.include_coo || (rel.coo_src_bytes > 0 && rel.coo_tgt_bytes > 0))
            {
                sec_features |= IMPULSE_SECTION_FEAT_HAS_COO;
            }
            if !is_virtual && rel.attributes.iter().any(|a| a.name == "weight") {
                sec_features |= IMP_REL_FEATURE_WEIGHTED;
            }

            let mut reserved2 = [0u8; 22];
            if is_virtual {
                let comp_count = rel.virtual_component_ids.len() as u16;
                reserved2[0..2].copy_from_slice(&comp_count.to_le_bytes());
                if rel.virtual_component_ids.len() > 10 {
                    reserved2[2..4].copy_from_slice(&0xFFFFu16.to_le_bytes());
                } else {
                    for (c_i, &cid) in rel.virtual_component_ids.iter().enumerate() {
                        reserved2[2 + c_i * 2..4 + c_i * 2].copy_from_slice(&cid.to_le_bytes());
                    }
                }
            }

            let rel_entry = RelationDirectoryEntry {
                relation_id: rel.relation_id,
                src_domain_id: rel.src_domain_id,
                tgt_domain_id: rel.tgt_domain_id,
                encoding_id: rel.encoding_id,
                node_id_width: rel.node_id_width,
                edge_index_width: rel.edge_index_width,
                reserved1: [0u8; 3],
                name_offset: rel_name_off,
                node_count: rel.node_count,
                edge_count: rel.edge_count,
                section_features: sec_features,
                csr_row_off_offset: rel.csr_row_off_offset,
                csr_row_off_bytes: rel.csr_row_off_bytes,
                csr_col_idx_offset: rel.csr_col_idx_offset,
                csr_col_idx_bytes: rel.csr_col_idx_bytes,
                csc_row_off_offset: rel.csc_row_off_offset,
                csc_row_off_bytes: rel.csc_row_off_bytes,
                csc_col_idx_offset: rel.csc_col_idx_offset,
                csc_col_idx_bytes: rel.csc_col_idx_bytes,
                attr_count: rel.attributes.len() as u16,
                reserved2,
            };
            let rel_bytes = unsafe {
                std::slice::from_raw_parts(
                    &rel_entry as *const RelationDirectoryEntry as *const u8,
                    std::mem::size_of::<RelationDirectoryEntry>(),
                )
            };
            dir_table_bytes.extend_from_slice(rel_bytes);
            if emit_vm {
                let mut ext64 = [0u8; 64];
                ext64[0..8].copy_from_slice(&rel.coo_src_offset.to_le_bytes());
                ext64[8..16].copy_from_slice(&rel.coo_src_bytes.to_le_bytes());
                ext64[16..24].copy_from_slice(&rel.coo_tgt_offset.to_le_bytes());
                ext64[24..32].copy_from_slice(&rel.coo_tgt_bytes.to_le_bytes());
                ext64[32..40].copy_from_slice(&rel.coo_edge_id_offset.to_le_bytes());
                ext64[40..48].copy_from_slice(&rel.coo_edge_id_bytes.to_le_bytes());
                ext64[48] = rel.coo_order;
                ext64[56..64].copy_from_slice(&rel.csc_edge_id_offset.to_le_bytes());
                dir_table_bytes.extend_from_slice(&ext64);
            }

            for (attr_idx, attr) in rel.attributes.iter().enumerate() {
                let attr_name_off = attr_name_offsets[rel_idx][attr_idx];
                let attr_desc = AttributeDescriptor {
                    name_offset: attr_name_off,
                    type_code: attr.type_code,
                    reserved1: attr.scale,
                    reserved2: attr.precision,
                    dimension: attr.dimension,
                    data_offset: attr.data_offset,
                    data_bytes: attr.data_bytes,
                    offsets_offset: attr.offsets_offset,
                    offsets_bytes: attr.offsets_bytes,
                };
                let desc_bytes = unsafe {
                    std::slice::from_raw_parts(
                        &attr_desc as *const AttributeDescriptor as *const u8,
                        std::mem::size_of::<AttributeDescriptor>(),
                    )
                };
                dir_table_bytes.extend_from_slice(desc_bytes);
            }
        }

        Self::align_buffer(&mut dir_table_bytes, 128);

        // 3c. Index Directory Table entries (64B)
        for (idx_idx, idx) in self.indexes.iter().enumerate() {
            let idx_name_off = index_name_offsets[idx_idx];
            let idx_entry = IndexDirectoryEntry {
                index_id: idx_idx as u32,
                domain_id: idx.domain_id,
                relation_id: idx.relation_id,
                attribute_index: idx.attribute_index,
                index_type: idx.index_type,
                reserved1: 0,
                name_offset: idx_name_off,
                data_offset: idx.data_offset,
                data_bytes: idx.data_bytes,
                payload_feature_mask: idx.payload_feature_mask,
                reserved_padding: [0; 24],
            };
            let entry_bytes = unsafe {
                std::slice::from_raw_parts(
                    &idx_entry as *const IndexDirectoryEntry as *const u8,
                    std::mem::size_of::<IndexDirectoryEntry>(),
                )
            };
            dir_table_bytes.extend_from_slice(entry_bytes);
        }

        debug_assert_eq!(dir_table_bytes.len(), dir_len);
        if dir_table_bytes.len() < aligned_dir_table_len {
            dir_table_bytes.resize(aligned_dir_table_len, 0x00);
        }

        // 4. Build Header Page 0 (4096 Bytes)
        let mut header = SnapshotHeader {
            magic: IMPULSE_MAGIC,
            version: target_version,
            data_offset: IMPULSE_DEFAULT_DATA_OFFSET,
            domain_count: self.domains.len() as u16,
            relation_count: self.relations.len() as u16,
            timestamp_ms: 1700000000000,
            required_features: self.global_required_features,
            footer_directory_offset: 0,
            footer_directory_bytes: 0,
            snapshot_uuid: [0u8; 16],
            header_checksum: 0,
            index_count: self.indexes.len() as u16,
            header_padding: [0u8; 4030],
        };

        let header_raw = unsafe {
            std::slice::from_raw_parts(&header as *const SnapshotHeader as *const u8, 0x3E)
        };
        header.header_checksum = compute_crc16(header_raw);

        let header_full_bytes = unsafe {
            std::slice::from_raw_parts(
                &header as *const SnapshotHeader as *const u8,
                std::mem::size_of::<SnapshotHeader>(),
            )
        };

        // 5. Pass 2 — Single-Pass Streaming Write (Header -> Directory -> Payloads -> Footer)
        let mut cw = CountingWriter::new(writer);
        cw.write_all_checked(header_full_bytes)?;
        cw.write_all_checked(&dir_table_bytes)?;
        debug_assert_eq!(cw.written, payload_base_offset);

        // 5a. Stream Node Domain Attribute Blocks
        for dom in &self.domains {
            if dom.attributes.is_empty() {
                continue;
            }
            cw.pad_to(4096)?;
            for attr in &dom.attributes {
                cw.pad_to(128)?;
                debug_assert_eq!(cw.written, attr.data_offset);
                cw.stream_source(&attr.data)?;

                if let Some(ref offs) = attr.offsets {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, attr.offsets_offset);
                    cw.stream_source(offs)?;
                }
            }
        }

        // 5b. Stream Relation Blocks
        for (rel, prep) in self.relations.iter().zip(prepared_rels.iter()) {
            let is_virtual = (rel.section_features & IMP_REL_FEATURE_VIRTUAL) != 0;
            if is_virtual {
                if rel.virtual_component_ids.len() > 10 {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csr_col_idx_offset);
                    for &cid in &rel.virtual_component_ids {
                        cw.write_all_checked(&cid.to_le_bytes())?;
                    }
                }
                continue;
            }

            cw.pad_to(4096)?;

            if let Some(ref sf) = rel.streaming_files {
                if rel.include_csr {
                    if let (Some(ref csr_row), Some(ref csr_col)) =
                        (&sf.csr_row_off, &sf.csr_col_idx)
                    {
                        cw.pad_to(128)?;
                        debug_assert_eq!(cw.written, rel.csr_row_off_offset);
                        cw.stream_source(csr_row)?;

                        cw.pad_to(128)?;
                        debug_assert_eq!(cw.written, rel.csr_col_idx_offset);
                        cw.stream_source(csr_col)?;
                    }
                }

                if rel.include_csc {
                    if let (Some(ref csc_row), Some(ref csc_col)) =
                        (&sf.csc_row_off, &sf.csc_col_idx)
                    {
                        if !csc_row.is_empty() {
                            cw.pad_to(128)?;
                            debug_assert_eq!(cw.written, rel.csc_row_off_offset);
                            cw.stream_source(csc_row)?;
                        }

                        cw.pad_to(128)?;
                        debug_assert_eq!(cw.written, rel.csc_col_idx_offset);
                        cw.stream_source(csc_col)?;

                        if emit_vm {
                            if let Some(ref csc_eid) = sf.csc_edge_ids {
                                if !csc_eid.is_empty() {
                                    cw.pad_to(128)?;
                                    debug_assert_eq!(cw.written, rel.csc_edge_id_offset);
                                    cw.stream_source(csc_eid)?;
                                }
                            }
                        }
                    }
                }

                if rel.include_coo {
                    if let (Some(ref coo_s), Some(ref coo_t)) = (&sf.coo_src, &sf.coo_tgt) {
                        if !coo_s.is_empty() {
                            cw.pad_to(128)?;
                            debug_assert_eq!(cw.written, rel.coo_src_offset);
                            cw.stream_source(coo_s)?;

                            cw.pad_to(128)?;
                            debug_assert_eq!(cw.written, rel.coo_tgt_offset);
                            cw.stream_source(coo_t)?;
                        }
                    }
                }
            } else {
                if let Some(ref coo_srcs) = rel.coo_src_indices {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csr_row_off_offset);
                    write_u32_slice_packed(&mut cw, coo_srcs, 4)?;

                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csr_col_idx_offset);
                    let col_w = if rel.node_id_width == 2 { 2 } else { 4 };
                    write_u32_slice_packed(&mut cw, &rel.col_indices, col_w)?;
                } else if let Some(ref flat_targets) = prep.flat_targets {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csr_col_idx_offset);
                    let col_w = if rel.node_id_width == 2 { 2 } else { 4 };
                    write_u32_slice_packed(&mut cw, flat_targets, col_w)?;
                } else if rel.include_csr {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csr_row_off_offset);
                    let row_w = if rel.edge_index_width == 8 { 8 } else { 4 };
                    write_u32_slice_packed(&mut cw, &rel.row_offsets, row_w)?;

                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csr_col_idx_offset);
                    let col_w = match rel.node_id_width {
                        2 => 2,
                        8 => 8,
                        _ => 4,
                    };
                    write_u32_slice_packed(&mut cw, &rel.col_indices, col_w)?;
                }

                if let Some(ref csc) = prep.csc {
                    let row_w = if rel.edge_index_width == 8 { 8 } else { 4 };
                    if !csc.row_offsets.is_empty() {
                        cw.pad_to(128)?;
                        debug_assert_eq!(cw.written, rel.csc_row_off_offset);
                        write_u32_slice_packed(&mut cw, &csc.row_offsets, row_w)?;
                    }

                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.csc_col_idx_offset);
                    let csc_col_w = match csc.src_width {
                        2 => 2,
                        8 => 8,
                        _ => 4,
                    };
                    write_u32_slice_packed(&mut cw, &csc.col_indices, csc_col_w)?;

                    if emit_vm && !csc.edge_ids.is_empty() {
                        cw.pad_to(128)?;
                        debug_assert_eq!(cw.written, rel.csc_edge_id_offset);
                        write_u32_slice_packed(&mut cw, &csc.edge_ids, row_w)?;
                    }
                }

                if let Some(ref coo) = prep.coo {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.coo_src_offset);
                    write_u32_slice_packed(&mut cw, &coo.srcs, coo.src_width)?;

                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, rel.coo_tgt_offset);
                    write_u32_slice_packed(&mut cw, &coo.tgts, coo.tgt_width)?;
                }
            }

            // Stream Edge Attributes
            for attr in &rel.attributes {
                cw.pad_to(128)?;
                debug_assert_eq!(cw.written, attr.data_offset);
                cw.stream_source(&attr.data)?;

                if let Some(ref offs) = attr.offsets {
                    cw.pad_to(128)?;
                    debug_assert_eq!(cw.written, attr.offsets_offset);
                    cw.stream_source(offs)?;
                }
            }
        }

        // 5c. Stream Index Blocks
        for idx in &self.indexes {
            cw.pad_to(128)?;
            debug_assert_eq!(cw.written, idx.data_offset);
            cw.stream_source(&idx.data)?;
        }

        debug_assert_eq!(cw.written, payload_end_offset);

        // 5d. Pad to 4KB and Write Footer Block at EOF
        cw.pad_to(4096)?;

        let mut footer_buf = Vec::new();
        let meta_count = self.metadata.len() as u32;
        footer_buf.extend_from_slice(&meta_count.to_le_bytes());

        for (k, v) in &self.metadata {
            let klen = k.len() as u16;
            footer_buf.extend_from_slice(&klen.to_le_bytes());
            footer_buf.extend_from_slice(k.as_bytes());

            let vlen = v.len() as u32;
            footer_buf.extend_from_slice(&vlen.to_le_bytes());
            footer_buf.extend_from_slice(v.as_bytes());
        }

        let footer_len = (footer_buf.len() + 16) as u64;
        let trailer = FooterTrailer {
            footer_length: footer_len,
            spec_version: target_version as u32,
            footer_magic: IMPULSE_MAGIC,
        };
        let trailer_bytes = unsafe {
            std::slice::from_raw_parts(
                &trailer as *const FooterTrailer as *const u8,
                std::mem::size_of::<FooterTrailer>(),
            )
        };
        footer_buf.extend_from_slice(trailer_bytes);

        cw.write_all_checked(&footer_buf)?;
        cw.inner.flush().map_err(|_| ImpulseError::IoFailure)?;

        Ok(())
    }

    pub fn finalize(&mut self) -> Result<(), ImpulseError> {
        let file = File::create(&self.output_path).map_err(|_| ImpulseError::IoFailure)?;
        let mut buf_writer = BufWriter::with_capacity(1 << 20, file);
        self.finalize_to_writer(&mut buf_writer)
    }

    pub fn finalize_to_bytes(&mut self) -> Result<Vec<u8>, ImpulseError> {
        let mut buf = Vec::new();
        self.finalize_to_writer(&mut buf)?;
        Ok(buf)
    }
}
