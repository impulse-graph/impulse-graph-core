//! Typed Domain Key Index, Out-of-Core External Chunked Merge-Sort, and Streaming Index Builders
//!
//! Designed to keep peak RSS well under `--memory-budget-mb` (default 512 MiB) when compiling
//! multi-million-node / tens-of-millions-edge graphs into `.imps` binary snapshots.

use crate::parquet_reader::{f32_to_f16_bits, parse_decimal64_str};
use impulse_graph::spec::KeyType;
use std::cmp::Reverse;
use std::collections::{BinaryHeap, HashMap};
use std::error::Error;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader, BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

const IO_BUF_CAPACITY: usize = 64 * 1024;
const MAX_MERGE_FAN_IN: usize = 64;

/// Formats a `u64` into decimal ASCII bytes on a stack buffer without heap allocation.
#[inline]
pub fn format_u64_stack(mut val: u64, buf: &mut [u8; 24]) -> &[u8] {
    if val == 0 {
        buf[23] = b'0';
        return &buf[23..24];
    }
    let mut pos = 24;
    while val > 0 {
        pos -= 1;
        buf[pos] = b'0' + (val % 10) as u8;
        val /= 10;
    }
    &buf[pos..24]
}

#[inline]
fn is_canonical_u64_str(s: &str) -> bool {
    !s.is_empty() && !(s.len() > 1 && s.starts_with('0')) && !s.starts_with('+')
}

/// Memory-efficient per-domain key-to-dense-ID index strictly preserving contiguous `0..N_d-1` IDs.
#[derive(Debug, Clone)]
pub enum DomainKeyIndex {
    /// Zero-RAM fast path for dense sequential unsigned integer IDs `0, 1, 2, ..., count - 1`.
    /// Seamlessly promotes to `Numeric` on a gap/out-of-order integer, or to `Strings` on
    /// non-u64 input.
    IdentityDense { count: u32 },
    /// Flat 16 B/entry map for sparse or out-of-order unsigned integer IDs (no heap `String`s).
    /// Seamlessly promotes to `Strings` if a non-u64 key is encountered.
    Numeric(HashMap<u64, u32>),
    /// General string key map (`string`/`uuid` domains). Looks up by `&str` before allocating.
    Strings(HashMap<String, u32>),
}

impl DomainKeyIndex {
    pub fn new_for_key_type(key_type: KeyType) -> Self {
        match key_type {
            KeyType::Int8
            | KeyType::Int16
            | KeyType::Int32
            | KeyType::Int64
            | KeyType::Uint8
            | KeyType::Uint16
            | KeyType::Uint32
            | KeyType::Uint64 => Self::IdentityDense { count: 0 },
            KeyType::Float32 | KeyType::Float64 | KeyType::String | KeyType::Uuid128 => {
                Self::Strings(HashMap::new())
            }
        }
    }

    #[inline]
    pub fn len(&self) -> usize {
        match self {
            Self::IdentityDense { count } => *count as usize,
            Self::Numeric(m) => m.len(),
            Self::Strings(m) => m.len(),
        }
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Read-only lookup by string slice without mutating or allocating.
    pub fn get_str(&self, s: &str) -> Option<u32> {
        match self {
            Self::IdentityDense { count } => {
                if is_canonical_u64_str(s) {
                    if let Ok(val) = s.parse::<u64>() {
                        if val < (*count as u64) {
                            return Some(val as u32);
                        }
                    }
                }
                None
            }
            Self::Numeric(m) => {
                if is_canonical_u64_str(s) {
                    if let Ok(val) = s.parse::<u64>() {
                        return m.get(&val).copied();
                    }
                }
                None
            }
            Self::Strings(m) => m.get(s).copied(),
        }
    }

    /// Resolves `s` to its contiguous dense ID (`0..N_d-1`), inserting if not present.
    #[inline]
    pub fn get_or_insert_str(&mut self, s: &str) -> u32 {
        match self {
            Self::IdentityDense { count } => {
                if is_canonical_u64_str(s) {
                    if let Ok(val) = s.parse::<u64>() {
                        let cur = *count as u64;
                        if val < cur {
                            return val as u32;
                        }
                        if val == cur {
                            let id = *count;
                            *count += 1;
                            return id;
                        }
                        // Gap or out-of-order integer: promote to Numeric
                        let c = *count;
                        let mut map = HashMap::with_capacity((c as usize).saturating_add(16));
                        for i in 0..c {
                            map.insert(i as u64, i);
                        }
                        map.insert(val, c);
                        *self = Self::Numeric(map);
                        return c;
                    }
                }
                // Non-u64 key (e.g. negative int or string): promote to Strings
                let c = *count;
                let mut map = HashMap::with_capacity((c as usize).saturating_add(16));
                for i in 0..c {
                    map.insert(i.to_string(), i);
                }
                map.insert(s.to_string(), c);
                *self = Self::Strings(map);
                c
            }
            Self::Numeric(map) => {
                if is_canonical_u64_str(s) {
                    if let Ok(val) = s.parse::<u64>() {
                        if let Some(&id) = map.get(&val) {
                            return id;
                        }
                        let next_id = map.len() as u32;
                        map.insert(val, next_id);
                        return next_id;
                    }
                }
                // Promote Numeric -> Strings
                let old = std::mem::take(map);
                let mut smap = HashMap::with_capacity(old.len().saturating_add(16));
                for (k, v) in old {
                    smap.insert(k.to_string(), v);
                }
                let id = if let Some(&existing) = smap.get(s) {
                    existing
                } else {
                    let next_id = smap.len() as u32;
                    smap.insert(s.to_string(), next_id);
                    next_id
                };
                *self = Self::Strings(smap);
                id
            }
            Self::Strings(map) => {
                if let Some(&id) = map.get(s) {
                    return id;
                }
                let next_id = map.len() as u32;
                map.insert(s.to_string(), next_id);
                next_id
            }
        }
    }

    /// Fast path for unsigned integer keys (e.g. from Parquet integer columns) without stringifying.
    #[inline]
    pub fn get_or_insert_u64(&mut self, val: u64) -> u32 {
        match self {
            Self::IdentityDense { count } => {
                let cur = *count as u64;
                if val < cur {
                    return val as u32;
                }
                if val == cur {
                    let id = *count;
                    *count += 1;
                    return id;
                }
                let c = *count;
                let mut map = HashMap::with_capacity((c as usize).saturating_add(16));
                for i in 0..c {
                    map.insert(i as u64, i);
                }
                map.insert(val, c);
                *self = Self::Numeric(map);
                c
            }
            Self::Numeric(map) => {
                if let Some(&id) = map.get(&val) {
                    return id;
                }
                let next_id = map.len() as u32;
                map.insert(val, next_id);
                next_id
            }
            Self::Strings(_) => {
                let mut buf = [0u8; 24];
                let bytes = format_u64_stack(val, &mut buf);
                let s = std::str::from_utf8(bytes).unwrap();
                self.get_or_insert_str(s)
            }
        }
    }
}

/// RAII temporary scratch directory for a single snapshot build.
///
/// NOTE: Declare `ScratchDirGuard` BEFORE `SnapshotWriter` in the same scope so that
/// `SnapshotWriter` (and its `PayloadSource::from_temp_file` entries) drops first,
/// followed by `ScratchDirGuard` removing the directory cleanly.
pub struct ScratchDirGuard {
    dir: PathBuf,
    counter: AtomicU64,
}

static GLOBAL_SCRATCH_SEQ: AtomicU64 = AtomicU64::new(0);

impl ScratchDirGuard {
    pub fn new(scratch_root: Option<&Path>) -> io::Result<Self> {
        let base = scratch_root
            .map(Path::to_path_buf)
            .unwrap_or_else(std::env::temp_dir);
        let pid = std::process::id();
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        let seq = GLOBAL_SCRATCH_SEQ.fetch_add(1, Ordering::Relaxed);
        let dir = base.join(format!("impulse-build-{}-{}-{}", pid, nanos, seq));
        fs::create_dir_all(&dir)?;
        Ok(Self {
            dir,
            counter: AtomicU64::new(0),
        })
    }

    pub fn path(&self) -> &Path {
        &self.dir
    }

    pub fn next_file(&self, label: &str) -> PathBuf {
        let id = self.counter.fetch_add(1, Ordering::Relaxed);
        self.dir.join(format!("{}_{}.bin", label, id))
    }
}

impl Drop for ScratchDirGuard {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.dir);
    }
}

/// Guard that ensures temporary run files are deleted even if a merge errors out.
struct RunFilesGuard(Vec<PathBuf>);

impl Drop for RunFilesGuard {
    fn drop(&mut self) {
        for p in &self.0 {
            let _ = fs::remove_file(p);
        }
    }
}

/// 8-byte edge record for Mode A (no edge attributes).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EdgePair {
    pub src: u32,
    pub tgt: u32,
}

impl EdgePair {
    #[inline]
    fn write_le(&self, w: &mut impl Write) -> io::Result<()> {
        let mut buf = [0u8; 8];
        buf[0..4].copy_from_slice(&self.src.to_le_bytes());
        buf[4..8].copy_from_slice(&self.tgt.to_le_bytes());
        w.write_all(&buf)
    }

    #[inline]
    fn read_le(r: &mut impl Read) -> io::Result<Option<Self>> {
        let mut buf = [0u8; 8];
        match r.read_exact(&mut buf) {
            Ok(()) => Ok(Some(Self {
                src: u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]),
                tgt: u32::from_le_bytes([buf[4], buf[5], buf[6], buf[7]]),
            })),
            Err(e) if e.kind() == io::ErrorKind::UnexpectedEof => Ok(None),
            Err(e) => Err(e),
        }
    }
}

/// Out-of-core chunked external merge-sorter for 8-byte `(src, tgt)` edge pairs.
pub struct ExternalPairSorter {
    buf: Vec<EdgePair>,
    max_items: usize,
    runs: Vec<PathBuf>,
    total_count: u64,
    label: &'static str,
}

impl ExternalPairSorter {
    pub fn new(max_chunk_bytes: usize, label: &'static str) -> Self {
        let max_items = (max_chunk_bytes / std::mem::size_of::<EdgePair>()).max(1);
        Self {
            buf: Vec::new(),
            max_items,
            runs: Vec::new(),
            total_count: 0,
            label,
        }
    }

    #[inline]
    pub fn push(&mut self, item: EdgePair, scratch: &ScratchDirGuard) -> io::Result<()> {
        self.buf.push(item);
        self.total_count += 1;
        if self.buf.len() >= self.max_items {
            self.spill_run(scratch)?;
        }
        Ok(())
    }

    pub fn has_spilled(&self) -> bool {
        !self.runs.is_empty()
    }

    pub fn total_count(&self) -> u64 {
        self.total_count
    }

    fn spill_run(&mut self, scratch: &ScratchDirGuard) -> io::Result<()> {
        if self.buf.is_empty() {
            return Ok(());
        }
        self.buf.sort_unstable_by_key(|e| (e.src, e.tgt));
        let path = scratch.next_file(self.label);
        let file = File::create(&path)?;
        let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, file);
        for item in &self.buf {
            item.write_le(&mut w)?;
        }
        w.flush()?;
        self.buf.clear();
        self.runs.push(path);
        Ok(())
    }

    /// Consumes the in-memory buffer sorted when no runs were spilled.
    pub fn take_in_memory_sorted(&mut self) -> Vec<EdgePair> {
        debug_assert!(self.runs.is_empty());
        let mut v = std::mem::take(&mut self.buf);
        v.sort_unstable_by_key(|e| (e.src, e.tgt));
        v
    }

    /// Merges all chunks in sorted `(src, tgt)` order, invoking `on_edge` for each record.
    pub fn merge_into<F>(
        &mut self,
        scratch: &ScratchDirGuard,
        mut on_edge: F,
    ) -> Result<u64, Box<dyn Error>>
    where
        F: FnMut(EdgePair) -> Result<(), Box<dyn Error>>,
    {
        if self.runs.is_empty() {
            let mut v = std::mem::take(&mut self.buf);
            v.sort_unstable_by_key(|e| (e.src, e.tgt));
            let count = v.len() as u64;
            for item in v {
                on_edge(item)?;
            }
            return Ok(count);
        }

        if !self.buf.is_empty() {
            self.spill_run(scratch)?;
        }
        self.buf = Vec::new(); // release chunk capacity before merge

        // Multi-pass reduction if runs exceed MAX_MERGE_FAN_IN to stay well within OS fd limits
        let mut active_runs = std::mem::take(&mut self.runs);
        while active_runs.len() > MAX_MERGE_FAN_IN {
            let mut next_level = Vec::new();
            let mut iter = active_runs.into_iter();
            loop {
                let batch: Vec<PathBuf> = iter.by_ref().take(MAX_MERGE_FAN_IN).collect();
                if batch.is_empty() {
                    break;
                }
                if batch.len() == 1 {
                    next_level.push(batch.into_iter().next().unwrap());
                    break;
                }
                let merged_path = scratch.next_file(self.label);
                {
                    let file = File::create(&merged_path)?;
                    let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, file);
                    kway_merge_pair_runs(batch, |e| {
                        e.write_le(&mut w)?;
                        Ok(())
                    })?;
                    w.flush()?;
                }
                next_level.push(merged_path);
            }
            active_runs = next_level;
        }

        kway_merge_pair_runs(active_runs, on_edge)
    }
}

fn kway_merge_pair_runs<F>(runs: Vec<PathBuf>, mut on_edge: F) -> Result<u64, Box<dyn Error>>
where
    F: FnMut(EdgePair) -> Result<(), Box<dyn Error>>,
{
    let _cleanup = RunFilesGuard(runs.clone());
    let mut readers: Vec<BufReader<File>> = Vec::with_capacity(runs.len());
    for p in &runs {
        readers.push(BufReader::with_capacity(IO_BUF_CAPACITY, File::open(p)?));
    }

    let mut heap: BinaryHeap<Reverse<(u32, u32, usize)>> = BinaryHeap::with_capacity(runs.len());
    for (idx, r) in readers.iter_mut().enumerate() {
        if let Some(item) = EdgePair::read_le(r)? {
            heap.push(Reverse((item.src, item.tgt, idx)));
        }
    }

    let mut count = 0u64;
    while let Some(Reverse((src, tgt, run_idx))) = heap.pop() {
        on_edge(EdgePair { src, tgt })?;
        count += 1;
        if let Some(next_item) = EdgePair::read_le(&mut readers[run_idx])? {
            heap.push(Reverse((next_item.src, next_item.tgt, run_idx)));
        }
    }

    drop(readers);
    Ok(count)
}

/// 16-byte edge record carrying a 64-bit payload:
/// - Mode B: packed fixed-width scalar edge attribute bytes (<= 8 bytes total)
/// - Mode C: original row index (`u64`) for attribute permutation
/// - CSC: `(tgt, src, csr_edge_idx)`
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EdgePayload {
    pub src: u32,
    pub tgt: u32,
    pub payload: u64,
}

impl EdgePayload {
    #[inline]
    fn write_le(&self, w: &mut impl Write) -> io::Result<()> {
        let mut buf = [0u8; 16];
        buf[0..4].copy_from_slice(&self.src.to_le_bytes());
        buf[4..8].copy_from_slice(&self.tgt.to_le_bytes());
        buf[8..16].copy_from_slice(&self.payload.to_le_bytes());
        w.write_all(&buf)
    }

    #[inline]
    fn read_le(r: &mut impl Read) -> io::Result<Option<Self>> {
        let mut buf = [0u8; 16];
        match r.read_exact(&mut buf) {
            Ok(()) => Ok(Some(Self {
                src: u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]),
                tgt: u32::from_le_bytes([buf[4], buf[5], buf[6], buf[7]]),
                payload: u64::from_le_bytes([
                    buf[8], buf[9], buf[10], buf[11], buf[12], buf[13], buf[14], buf[15],
                ]),
            })),
            Err(e) if e.kind() == io::ErrorKind::UnexpectedEof => Ok(None),
            Err(e) => Err(e),
        }
    }
}

/// Out-of-core chunked external merge-sorter for 16-byte `(src, tgt, payload)` edge records.
pub struct ExternalPayloadSorter {
    buf: Vec<EdgePayload>,
    max_items: usize,
    runs: Vec<PathBuf>,
    total_count: u64,
    label: &'static str,
}

impl ExternalPayloadSorter {
    pub fn new(max_chunk_bytes: usize, label: &'static str) -> Self {
        let max_items = (max_chunk_bytes / std::mem::size_of::<EdgePayload>()).max(1);
        Self {
            buf: Vec::new(),
            max_items,
            runs: Vec::new(),
            total_count: 0,
            label,
        }
    }

    #[inline]
    pub fn push(&mut self, item: EdgePayload, scratch: &ScratchDirGuard) -> io::Result<()> {
        self.buf.push(item);
        self.total_count += 1;
        if self.buf.len() >= self.max_items {
            self.spill_run(scratch)?;
        }
        Ok(())
    }

    pub fn has_spilled(&self) -> bool {
        !self.runs.is_empty()
    }

    pub fn total_count(&self) -> u64 {
        self.total_count
    }

    fn spill_run(&mut self, scratch: &ScratchDirGuard) -> io::Result<()> {
        if self.buf.is_empty() {
            return Ok(());
        }
        self.buf.sort_unstable_by_key(|e| (e.src, e.tgt, e.payload));
        let path = scratch.next_file(self.label);
        let file = File::create(&path)?;
        let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, file);
        for item in &self.buf {
            item.write_le(&mut w)?;
        }
        w.flush()?;
        self.buf.clear();
        self.runs.push(path);
        Ok(())
    }

    /// Consumes the in-memory buffer sorted when no runs were spilled.
    pub fn take_in_memory_sorted(&mut self) -> Vec<EdgePayload> {
        debug_assert!(self.runs.is_empty());
        let mut v = std::mem::take(&mut self.buf);
        v.sort_unstable_by_key(|e| (e.src, e.tgt, e.payload));
        v
    }

    /// Merges all chunks in sorted `(src, tgt, payload)` order, invoking `on_edge` for each record.
    pub fn merge_into<F>(
        &mut self,
        scratch: &ScratchDirGuard,
        mut on_edge: F,
    ) -> Result<u64, Box<dyn Error>>
    where
        F: FnMut(EdgePayload) -> Result<(), Box<dyn Error>>,
    {
        if self.runs.is_empty() {
            let mut v = std::mem::take(&mut self.buf);
            v.sort_unstable_by_key(|e| (e.src, e.tgt, e.payload));
            let count = v.len() as u64;
            for item in v {
                on_edge(item)?;
            }
            return Ok(count);
        }

        if !self.buf.is_empty() {
            self.spill_run(scratch)?;
        }
        self.buf = Vec::new();

        let mut active_runs = std::mem::take(&mut self.runs);
        while active_runs.len() > MAX_MERGE_FAN_IN {
            let mut next_level = Vec::new();
            let mut iter = active_runs.into_iter();
            loop {
                let batch: Vec<PathBuf> = iter.by_ref().take(MAX_MERGE_FAN_IN).collect();
                if batch.is_empty() {
                    break;
                }
                if batch.len() == 1 {
                    next_level.push(batch.into_iter().next().unwrap());
                    break;
                }
                let merged_path = scratch.next_file(self.label);
                {
                    let file = File::create(&merged_path)?;
                    let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, file);
                    kway_merge_payload_runs(batch, |e| {
                        e.write_le(&mut w)?;
                        Ok(())
                    })?;
                    w.flush()?;
                }
                next_level.push(merged_path);
            }
            active_runs = next_level;
        }

        kway_merge_payload_runs(active_runs, on_edge)
    }
}

fn kway_merge_payload_runs<F>(runs: Vec<PathBuf>, mut on_edge: F) -> Result<u64, Box<dyn Error>>
where
    F: FnMut(EdgePayload) -> Result<(), Box<dyn Error>>,
{
    let _cleanup = RunFilesGuard(runs.clone());
    let mut readers: Vec<BufReader<File>> = Vec::with_capacity(runs.len());
    for p in &runs {
        readers.push(BufReader::with_capacity(IO_BUF_CAPACITY, File::open(p)?));
    }

    let mut heap: BinaryHeap<Reverse<(u32, u32, u64, usize)>> =
        BinaryHeap::with_capacity(runs.len());
    for (idx, r) in readers.iter_mut().enumerate() {
        if let Some(item) = EdgePayload::read_le(r)? {
            heap.push(Reverse((item.src, item.tgt, item.payload, idx)));
        }
    }

    let mut count = 0u64;
    while let Some(Reverse((src, tgt, payload, run_idx))) = heap.pop() {
        on_edge(EdgePayload { src, tgt, payload })?;
        count += 1;
        if let Some(next_item) = EdgePayload::read_le(&mut readers[run_idx])? {
            heap.push(Reverse((
                next_item.src,
                next_item.tgt,
                next_item.payload,
                run_idx,
            )));
        }
    }

    drop(readers);
    Ok(count)
}

/// Specification for a single inline Mode B fixed-width scalar edge attribute packed into `u64`.
#[derive(Debug, Clone)]
pub struct ModeBAttrSpec {
    pub name: String,
    pub col_name: String,
    pub type_code: u8,
    pub precision: u16,
    pub scale: u8,
    pub byte_offset: usize,
    pub byte_width: usize,
}

impl ModeBAttrSpec {
    /// Parses a trimmed string field into native LE bytes in `out[0..self.byte_width]`.
    #[inline]
    pub fn parse_str_into(&self, raw: &str, out: &mut [u8]) -> Result<(), Box<dyn Error>> {
        let s = raw.trim();
        let is_missing = s.is_empty() || s.eq_ignore_ascii_case("null") || s == "NA";
        match self.type_code {
            0x01 => {
                let v: i8 = if is_missing {
                    0
                } else if s.eq_ignore_ascii_case("true") {
                    1
                } else if s.eq_ignore_ascii_case("false") {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0] = v as u8;
            }
            0x02 => {
                let v: i16 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..2].copy_from_slice(&v.to_le_bytes());
            }
            0x03 => {
                let v: i32 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..4].copy_from_slice(&v.to_le_bytes());
            }
            0x04 | 0x08 | 0x09 => {
                let v: i64 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..8].copy_from_slice(&v.to_le_bytes());
            }
            0x05 => {
                let v = if is_missing {
                    0u16
                } else {
                    f32_to_f16_bits(s.parse::<f32>().unwrap_or(0.0))
                };
                out[0..2].copy_from_slice(&v.to_le_bytes());
            }
            0x06 => {
                let v: f32 = if is_missing {
                    0.0
                } else {
                    s.parse().unwrap_or(0.0)
                };
                out[0..4].copy_from_slice(&v.to_le_bytes());
            }
            0x07 => {
                let v: f64 = if is_missing {
                    0.0
                } else {
                    s.parse().unwrap_or(0.0)
                };
                out[0..8].copy_from_slice(&v.to_le_bytes());
            }
            0x11 => {
                let v: u8 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0] = v;
            }
            0x12 => {
                let v: u16 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..2].copy_from_slice(&v.to_le_bytes());
            }
            0x13 => {
                let v: u32 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..4].copy_from_slice(&v.to_le_bytes());
            }
            0x14 => {
                let v: u64 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..8].copy_from_slice(&v.to_le_bytes());
            }
            0x15 => {
                let v: i64 = if is_missing {
                    0
                } else {
                    parse_decimal64_str(s, self.precision, self.scale)?
                };
                out[0..8].copy_from_slice(&v.to_le_bytes());
            }
            _ => {
                let v: i32 = if is_missing {
                    0
                } else {
                    s.parse().unwrap_or(0)
                };
                out[0..4].copy_from_slice(&v.to_le_bytes());
            }
        }
        Ok(())
    }
}

/// Writes an integer in little-endian using 2, 4, or 8 bytes.
#[inline]
pub fn write_width_u64(w: &mut impl Write, val: u64, width: u8) -> io::Result<()> {
    match width {
        2 => w.write_all(&(val as u16).to_le_bytes()),
        8 => w.write_all(&val.to_le_bytes()),
        _ => w.write_all(&(val as u32).to_le_bytes()),
    }
}

/// Appends trailing `edge_count` entries to a CSR or CSC `row_offsets` binary file
/// so its length matches `(final_node_count + 1) * edge_index_width`.
pub fn pad_row_offsets_file(
    path: &Path,
    written_entries: u64,
    final_node_count: u64,
    edge_count: u64,
    edge_index_width: u8,
) -> Result<u64, Box<dyn Error>> {
    let target_entries = final_node_count + 1;
    if written_entries < target_entries {
        let file = OpenOptions::new().append(true).open(path)?;
        let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, file);
        for _ in written_entries..target_entries {
            write_width_u64(&mut w, edge_count, edge_index_width)?;
        }
        w.flush()?;
    }
    let w_bytes: u64 = if edge_index_width == 8 { 8 } else { 4 };
    Ok(target_entries * w_bytes)
}

/// 1-pass streaming builder for `_domain_index` (`IMP_INDEX_MINIMAL_PERFECT_HASH`, type 4).
///
/// Binary layout (100% byte-for-byte identical to the original in-memory builder):
/// - `[0..8]`:   `key_count: u64` LE (`max(16, (map.len() as f64 * 1.5) as u64)`)
/// - `[8..16]`:  `seed: u64` LE (`0x1234567890ABCDEF`)
/// - `[16..20]`: `string_table_bytes: u32` LE
/// - `[20..32]`: `[0u8; 12]`
/// - `[32..32 + string_table_bytes]`: `string_pool` starting with `[0u8]`, followed by `key\0` entries
/// - `[32 + string_table_bytes..]`: `table` (`key_count * 8` bytes of `[offset: u32 LE, node_id: u32 LE]`)
pub fn write_streaming_domain_index(
    domain_id: u16,
    map: &DomainKeyIndex,
    scratch: &ScratchDirGuard,
) -> Result<(PathBuf, u64), Box<dyn Error>> {
    let key_count = std::cmp::max(16, (map.len() as f64 * 1.5) as u64);
    let seed = 0x1234567890ABCDEF_u64;

    let path = scratch.next_file(&format!("dom_idx_{}", domain_id));
    let file = OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(true)
        .open(&path)?;
    let mut w = BufWriter::with_capacity(IO_BUF_CAPACITY, file);

    // 32-byte header (string_table_bytes patched after streaming string_pool)
    w.write_all(&key_count.to_le_bytes())?;
    w.write_all(&seed.to_le_bytes())?;
    w.write_all(&0u32.to_le_bytes())?;
    w.write_all(&[0u8; 12])?;

    // Leading NUL byte at offset 0 of string_pool
    w.write_all(&[0u8])?;
    let mut string_pool_len: u64 = 1;

    let mut table = vec![0u8; (key_count as usize) * 8];

    #[inline]
    fn insert_entry(
        key_bytes: &[u8],
        nid: u32,
        w: &mut BufWriter<File>,
        string_pool_len: &mut u64,
        table: &mut [u8],
        key_count: u64,
        seed: u64,
    ) -> Result<(), Box<dyn Error>> {
        let off = u32::try_from(*string_pool_len)
            .map_err(|_| "Domain index string pool exceeded 4 GiB u32 offset limit")?;
        w.write_all(key_bytes)?;
        w.write_all(&[0u8])?;
        *string_pool_len += (key_bytes.len() as u64) + 1;

        let mut h = 14695981039346656037_u64 ^ seed;
        for &b in key_bytes {
            h ^= b as u64;
            h = h.wrapping_mul(1099511628211);
        }

        let mut slot = (h % key_count) as usize;
        let start_slot = slot;
        loop {
            let base = slot * 8;
            let k_off = u32::from_le_bytes([
                table[base],
                table[base + 1],
                table[base + 2],
                table[base + 3],
            ]);
            if k_off == 0 {
                table[base..base + 4].copy_from_slice(&off.to_le_bytes());
                table[base + 4..base + 8].copy_from_slice(&nid.to_le_bytes());
                break;
            }
            slot = (slot + 1) % (key_count as usize);
            if slot == start_slot {
                return Err("Domain index hash table full".into());
            }
        }
        Ok(())
    }

    match map {
        DomainKeyIndex::IdentityDense { count } => {
            let mut stack_buf = [0u8; 24];
            for nid in 0..*count {
                let kb = format_u64_stack(nid as u64, &mut stack_buf);
                insert_entry(
                    kb,
                    nid,
                    &mut w,
                    &mut string_pool_len,
                    &mut table,
                    key_count,
                    seed,
                )?;
            }
        }
        DomainKeyIndex::Numeric(m) => {
            let mut stack_buf = [0u8; 24];
            for (&k, &nid) in m {
                let kb = format_u64_stack(k, &mut stack_buf);
                insert_entry(
                    kb,
                    nid,
                    &mut w,
                    &mut string_pool_len,
                    &mut table,
                    key_count,
                    seed,
                )?;
            }
        }
        DomainKeyIndex::Strings(m) => {
            for (k, &nid) in m {
                insert_entry(
                    k.as_bytes(),
                    nid,
                    &mut w,
                    &mut string_pool_len,
                    &mut table,
                    key_count,
                    seed,
                )?;
            }
        }
    }

    let string_table_bytes = u32::try_from(string_pool_len)
        .map_err(|_| "Domain index string pool exceeded 4 GiB u32 length limit")?;
    w.write_all(&table)?;
    drop(table);
    w.flush()?;

    // Patch string_table_bytes at header offset 16
    let mut inner = w.into_inner()?;
    inner.seek(SeekFrom::Start(16))?;
    inner.write_all(&string_table_bytes.to_le_bytes())?;
    inner.flush()?;

    let total_len = 32 + string_pool_len + key_count * 8;
    Ok((path, total_len))
}
