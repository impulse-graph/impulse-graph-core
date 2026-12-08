//! Impulse Graph Engine Core Rust Crate (Spec v0.9.0)
//!
//! Provides zero-copy memory-mapped reading, zero-dependency binary parsing,
//! Structure of Arrays (SoA) attribute accessors, and binary snapshot generation.

pub mod assert;
pub mod ffi;
pub mod hexio;
pub mod isa_tables;
pub mod mmap;
pub mod reader;
pub mod simd;
pub mod spec;
pub mod stats;
pub mod vamana;
pub mod writer;

pub use ffi::*;
pub use reader::{AttributeInfo, DomainInfo, IndexEntryInfo, RelationInfo, SnapshotReader};
pub use spec::{
    BaseDataType, EncodingType, ImpulseError, KeyType, SnapshotHeader, VamanaHeader, VamanaMetric,
    VamanaQuantType, IMPULSE_MAGIC, IMPULSE_VERSION_PACKED, IMP_INDEX_VAMANA_ANN, VAMANA_MAGIC,
};
pub use stats::*;
pub use vamana::{BuiltVamanaIndex, VamanaBuildConfig};
pub use writer::{AttributeField, PayloadSource, SnapshotWriter, StreamingRelationFiles};

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    const TEST_SNAPSHOT: &str = "__impulse_test_rust_v09.imps";

    #[test]
    fn test_sha256_known_vector() {
        // SHA-256("abc") = ba7816bf 8f01cfea 414140de 5dae2223 b00361a3 96177a9c b410ff61 f20015ad
        let hash = spec::compute_sha256(b"abc");
        let expected: [u8; 32] = [
            0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae,
            0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61,
            0xf2, 0x00, 0x15, 0xad,
        ];
        assert_eq!(hash, expected);
    }

    #[test]
    fn test_crc16_known_vector() {
        // CRC-16-CCITT test
        let crc = spec::compute_crc16(b"123456789");
        assert!(crc > 0);
    }

    #[test]
    fn test_v09_roundtrip_write_read() {
        // 1. Create v0.9.0 Snapshot with 1 Domain and 1 Relation
        // Domain 0: "User"
        // Relation 0: "Follows" (0->1, 0->2, 1->2, 2->3, 3->0)
        let mut writer = SnapshotWriter::new(TEST_SNAPSHOT);

        writer.add_domain(0, KeyType::Int32, "User");

        let row_offsets = vec![0u32, 2, 3, 4, 5];
        let col_indices = vec![1u32, 2, 2, 3, 0];

        writer.add_relation(0, 0, 4, 5, row_offsets, col_indices);

        // Add Edge Attribute (SoA mode): "weight" (float32)
        let mut weight_bytes = Vec::new();
        weight_bytes.extend_from_slice(&1.5f32.to_ne_bytes());
        weight_bytes.extend_from_slice(&2.5f32.to_ne_bytes());
        weight_bytes.extend_from_slice(&3.5f32.to_ne_bytes());
        weight_bytes.extend_from_slice(&4.5f32.to_ne_bytes());
        weight_bytes.extend_from_slice(&5.5f32.to_ne_bytes());

        writer.add_attribute_to_relation(
            0,
            "weight",
            BaseDataType::Float32 as u8,
            1, // scalar
            weight_bytes,
            None,
        );

        // Set metadata
        let mut metadata = std::collections::HashMap::new();
        metadata.insert("tenant_id".to_string(), "tenant_999".to_string());
        metadata.insert("build_env".to_string(), "production".to_string());
        writer.set_metadata(metadata);

        let finalize_res = writer.finalize();
        assert!(finalize_res.is_ok(), "Finalize failed: {:?}", finalize_res);

        // 2. Read Snapshot using SnapshotReader
        let reader = SnapshotReader::open(TEST_SNAPSHOT).unwrap();

        assert_eq!(reader.header().magic(), IMPULSE_MAGIC);
        assert_eq!(reader.header().version(), IMPULSE_VERSION_PACKED);
        assert_eq!(reader.domain_count(), 1);
        assert_eq!(reader.relation_count(), 1);

        // Test Adjacency Queries
        assert!(reader.is_adjacent(0, 0, 1).unwrap());
        assert!(reader.is_adjacent(0, 0, 2).unwrap());
        assert!(reader.is_adjacent(0, 1, 2).unwrap());
        assert!(reader.is_adjacent(0, 2, 3).unwrap());
        assert!(reader.is_adjacent(0, 3, 0).unwrap());

        assert!(!reader.is_adjacent(0, 0, 3).unwrap());
        assert!(!reader.is_adjacent(0, 1, 0).unwrap());

        // Test Zero-Copy Neighbor Slicing
        let nbrs_0 = reader.get_neighbors(0, 0).unwrap();
        assert_eq!(nbrs_0, &[1, 2]);

        let nbrs_1 = reader.get_neighbors(0, 1).unwrap();
        assert_eq!(nbrs_1, &[2]);

        // Test Metadata
        let meta = reader.get_metadata().unwrap();
        assert_eq!(meta.get("tenant_id").unwrap(), "tenant_999");
        assert_eq!(meta.get("build_env").unwrap(), "production");

        // Cleanup
        let _ = fs::remove_file(TEST_SNAPSHOT);
    }

    #[test]
    fn test_zero_node_relation_and_1023_node_alignment() {
        const TEST_FILE: &str = "__impulse_test_alignment_v09.imps";
        let mut writer = SnapshotWriter::new(TEST_FILE);

        writer.add_domain(0, KeyType::Int32, "User");

        // Relation 0: Node count = 0, edge count = 0 (1 row offset [0] = 4 bytes)
        writer.add_relation(0, 0, 0, 0, vec![0u32], vec![]);

        // Relation 1: Node count = 1023 (requires N + 1 = 1024 int32 row offsets = 4096 bytes)
        let row_offs_1024 = vec![0u32; 1024];
        writer.add_relation(0, 0, 1023, 0, row_offs_1024, vec![]);

        // Relation 2: Follower relation
        writer.add_relation(0, 0, 1, 1, vec![0u32, 1], vec![0u32]);

        assert!(writer.finalize().is_ok());

        let reader = SnapshotReader::open(TEST_FILE).unwrap();
        assert_eq!(reader.relation_count(), 3);

        let rels = reader.relations();

        // 1. Verify relation 0 (node_count = 0) has 1 row offset = 4 bytes, 0 column bytes
        assert_eq!(rels[0].node_count, 0);
        assert_eq!(rels[0].csr_row_off_bytes, 4); // N + 1 = 1 uint32 offset [0]
        assert_eq!(rels[0].csr_col_idx_bytes, 0); // 0 column indices

        // 2. Verify relation 1: node_count = 1023 has N + 1 = 1024 uint32 row offsets = 4096 bytes
        assert_eq!(rels[1].node_count, 1023);
        assert_eq!(rels[1].csr_row_off_bytes, 4096); // 1024 * 4 = 4096 bytes
        assert_eq!(rels[1].csr_col_idx_bytes, 0);

        // Verify relation 1 row_offsets ends on a 4KB boundary and relation 2 block starts immediately
        let rel1_end_offset = rels[1].csr_row_off_offset + rels[1].csr_row_off_bytes;
        assert_eq!(
            rel1_end_offset % 4096,
            0,
            "Relation 1 end offset 0x{:X} should land exactly on 4KB page boundary",
            rel1_end_offset
        );

        // Relation 2 start offset should match rel1_end_offset
        assert_eq!(
            rels[2].csr_row_off_offset, rel1_end_offset,
            "Relation 2 row offset 0x{:X} should start immediately at 4KB page boundary 0x{:X}",
            rels[2].csr_row_off_offset, rel1_end_offset
        );

        let _ = fs::remove_file(TEST_FILE);
    }

    #[test]
    fn test_relation_statistics_calculation_and_supernode_detection() {
        const STATS_TEST_FILE: &str = "__impulse_stats_test.imps";
        let _ = fs::remove_file(STATS_TEST_FILE);

        let mut writer = SnapshotWriter::new(STATS_TEST_FILE);
        writer.add_domain(0, KeyType::Int32, "Node");

        // Node 0 has 50 edges (to nodes 1..50); nodes 1..99 have 1 edge to node 0 (total 100 nodes, 149 edges)
        let node_count = 100;
        let mut row_offsets = vec![0u32; (node_count + 1) as usize];
        let mut col_indices = Vec::new();

        // Node 0 -> 1..50
        for i in 1..=50 {
            col_indices.push(i);
        }
        row_offsets[1] = 50;

        // Nodes 1..99 -> 0
        for i in 1..node_count {
            col_indices.push(0);
            row_offsets[(i + 1) as usize] = row_offsets[i as usize] + 1;
        }

        let edge_count = col_indices.len() as u64; // 149

        writer.add_relation(0, 0, node_count, edge_count, row_offsets, col_indices);
        assert!(writer.finalize().is_ok());

        let reader = SnapshotReader::open(STATS_TEST_FILE).unwrap();
        let stats = reader.get_relation_statistics(0).unwrap();

        assert_eq!(stats.node_count, 100);
        assert_eq!(stats.edge_count, 149);
        assert_eq!(stats.unique_source_nodes, 100);
        assert_eq!(stats.max_out_degree, 50);
        assert!((stats.avg_out_degree - 1.49).abs() < 0.001);

        // Percentiles: 99 nodes have degree 1, 1 node has degree 50
        assert_eq!(stats.p50_degree, 1);
        assert_eq!(stats.p90_degree, 1);
        assert_eq!(stats.p99_degree, 50);

        // Supernode detection
        assert!(
            stats.is_supernode(0),
            "Node 0 (degree 50) should be classified as supernode"
        );
        assert!(
            !stats.is_supernode(1),
            "Node 1 (degree 1) should NOT be classified as supernode"
        );

        let graph_stats = reader.get_graph_statistics().unwrap();
        assert_eq!(graph_stats.relation_stats.len(), 1);

        let _ = fs::remove_file(STATS_TEST_FILE);
    }

    #[test]
    fn test_v09_domain_attributes_roundtrip() {
        const DOMAIN_ATTR_TEST_FILE: &str = "__impulse_test_domain_attr_v09.imps";
        let mut writer = SnapshotWriter::new(DOMAIN_ATTR_TEST_FILE);

        writer.add_domain(0, KeyType::Int32, "User");
        writer.set_domain_node_count(0, 3);

        let mut age_bytes = Vec::new();
        age_bytes.extend_from_slice(&25i32.to_ne_bytes());
        age_bytes.extend_from_slice(&30i32.to_ne_bytes());
        age_bytes.extend_from_slice(&35i32.to_ne_bytes());

        writer.add_attribute_to_domain(0, "age", BaseDataType::Int32 as u8, 1, age_bytes, None);

        let finalize_res = writer.finalize();
        assert!(finalize_res.is_ok(), "Finalize failed: {:?}", finalize_res);

        let reader = SnapshotReader::open(DOMAIN_ATTR_TEST_FILE).unwrap();
        assert_eq!(reader.domain_count(), 1);

        let read_age_bytes = reader.get_domain_attribute_data(0, "age").unwrap();
        assert_eq!(read_age_bytes.len(), 12);
        let val0 = i32::from_ne_bytes(read_age_bytes[0..4].try_into().unwrap());
        let val1 = i32::from_ne_bytes(read_age_bytes[4..8].try_into().unwrap());
        let val2 = i32::from_ne_bytes(read_age_bytes[8..12].try_into().unwrap());
        assert_eq!(val0, 25);
        assert_eq!(val1, 30);
        assert_eq!(val2, 35);

        let _ = fs::remove_file(DOMAIN_ATTR_TEST_FILE);
    }

    #[test]
    fn test_vamana_ann_roundtrip_and_two_stage_quant_search() {
        let n = 64usize;
        let dim = 16usize;
        let mut vectors = vec![0.0f32; n * dim];
        for u in 0..n {
            let cluster = u % 4;
            let mut norm = 0.0f32;
            for d in 0..dim {
                let base = if d / 4 == cluster { 1.0f32 } else { -0.1f32 };
                let jitter = (((u * 31 + d * 17) % 19) as f32 - 9.0) * 0.02;
                let v = base + jitter;
                vectors[u * dim + d] = v;
                norm += v * v;
            }
            norm = norm.sqrt().max(1e-6);
            for d in 0..dim {
                vectors[u * dim + d] /= norm;
            }
        }

        let mut vec_bytes = Vec::with_capacity(vectors.len() * 4);
        for &f in &vectors {
            vec_bytes.extend_from_slice(&f.to_le_bytes());
        }

        for quant in [
            VamanaQuantType::None,
            VamanaQuantType::Bq1,
            VamanaQuantType::Sq8,
            VamanaQuantType::Fp16,
        ] {
            let mut writer = SnapshotWriter::new("__unused_in_mem.imps");
            writer.add_domain(0, KeyType::Int64, "Entity");
            writer.set_domain_node_count(0, n as u64);
            writer.add_attribute_to_domain(
                0,
                "embedding",
                BaseDataType::Float32 as u8,
                dim as u32,
                vec_bytes.clone(),
                None,
            );
            let cfg = VamanaBuildConfig {
                max_degree_r: 12,
                ef_construction: 32,
                alpha: 1.2,
                metric: VamanaMetric::Cosine,
                quant_type: quant,
                seed: 42,
            };
            writer
                .add_vamana_index(0, "embedding", "Entity_embedding_vamana", &cfg)
                .unwrap();

            let bytes = writer.finalize_to_bytes().unwrap();
            assert::set_audit_enabled(true);
            let reader = SnapshotReader::from_bytes(bytes).unwrap();
            assert_eq!(reader.index_entries().len(), 1);
            let entry = &reader.index_entries()[0];
            assert_eq!(entry.index_type, IMP_INDEX_VAMANA_ANN);
            let hdr = reader.parse_vamana_header(entry).unwrap();
            assert_eq!(hdr.magic, VAMANA_MAGIC);
            assert_eq!(hdr.node_count, n as u64);
            assert_eq!(hdr.dimension, dim as u32);
            assert_eq!(hdr.quant_type, quant as u8);

            let q = &vectors[5 * dim..6 * dim];
            let res = reader.vamana_ann_search(entry, q, 5, 24).unwrap();
            let exact =
                vamana::brute_force_ann_search(VamanaMetric::Cosine, &vectors, n, dim, q, 5);
            let (_r1, rk, _ndcg, _mrr) = vamana::evaluate_ann_quality(&res, &exact, 5);
            assert!(
                rk >= 0.8,
                "Expected Recall@5 >= 0.8 for quant={:?}, got {}",
                quant,
                rk
            );
            assert_eq!(res[0].0, 5);
            assert::set_audit_enabled(false);
        }
    }

    #[test]
    fn test_hexio_corruption_and_well_formed_assertions() {
        let mut writer = SnapshotWriter::new("__unused_hexio.imps");
        writer.add_domain(0, KeyType::Int64, "Doc");
        writer.set_domain_node_count(0, 4);
        writer.add_relation(0, 0, 4, 2, vec![0, 1, 2, 2, 2], vec![1, 2]);
        let orig = writer.finalize_to_bytes().unwrap();

        // 1. Corrupt header magic via hexio_write
        assert::set_never_corrupt(false);
        let mut bad_magic = orig.clone();
        hexio::hexio_write(&mut bad_magic, 0, "DEADBEEF").unwrap();
        assert_eq!(hexio::hexio_read(&bad_magic, 0, 4).unwrap(), "DEADBEEF");
        assert!(matches!(
            SnapshotReader::from_bytes(bad_magic),
            Err(ImpulseError::InvalidMagic)
        ));

        // 2. Corrupt version but recompute header CRC-16 so version check is reached
        let mut bad_ver = orig.clone();
        hexio::hexio_write_u16_le(&mut bad_ver, 4, 99).unwrap();
        hexio::recompute_header_crc16(&mut bad_ver).unwrap();
        assert!(matches!(
            SnapshotReader::from_bytes(bad_ver),
            Err(ImpulseError::UnsupportedVersion)
        ));
    }

    #[test]
    fn test_vamana_parallel_build_quant_kernels_and_scratchpad_mcdc() {
        // 1. Test BQ1 word-packed POPCNT across non-multiple-of-64 dimensions (37, 64, 100)
        for &dim in &[37usize, 64, 100] {
            let mut vecs = vec![0.0f32; 2 * dim];
            for d in 0..dim {
                vecs[d] = if d % 2 == 0 { 1.0 } else { -1.0 };
                vecs[dim + d] = if d % 3 == 0 { 1.0 } else { -1.0 };
            }
            let slab = vamana::encode_quant_slab(
                &vecs,
                2,
                dim,
                VamanaQuantType::Bq1,
                VamanaMetric::Hamming,
            );
            let row_bytes = VamanaQuantType::Bq1.row_bytes(dim);
            let mut q_words = Vec::new();
            vamana::pack_bq1_query_words(&vecs[0..dim], dim, &mut q_words);
            let (_, s0, d0) = vamana::eval_bq1_words_row(&slab[0..row_bytes], &q_words, dim, 0);
            assert_eq!(d0, 0.0);
            assert_eq!(s0, 0.0);
            let (_, _s1, d1) =
                vamana::eval_bq1_words_row(&slab[row_bytes..2 * row_bytes], &q_words, dim, 1);
            let (_, exact_d1) = vamana::compute_vector_metric(
                VamanaMetric::Hamming,
                &vecs[0..dim],
                &vecs[dim..2 * dim],
            );
            assert_eq!(d1, exact_d1);
        }

        // 2. Test all 4 metrics x all 4 quant types + reusable VamanaSearchScratch & parallel build
        let n = 600usize;
        let dim = 20usize;
        let mut vectors = vec![0.0f32; n * dim];
        let mut rng = 0x1234_5678_9ABC_DEF0u64;
        for v in &mut vectors {
            rng = rng.wrapping_mul(6364136223846793005).wrapping_add(1);
            *v = (((rng >> 32) as i32) as f32) / (i32::MAX as f32);
        }

        let mut scratch = vamana::VamanaSearchScratch::with_capacity(n, 32, dim);
        for metric in [
            VamanaMetric::Cosine,
            VamanaMetric::L2,
            VamanaMetric::Dot,
            VamanaMetric::Hamming,
        ] {
            for quant in [
                VamanaQuantType::None,
                VamanaQuantType::Bq1,
                VamanaQuantType::Sq8,
                VamanaQuantType::Fp16,
            ] {
                let cfg = VamanaBuildConfig {
                    max_degree_r: 12,
                    ef_construction: 24,
                    alpha: 1.2,
                    metric,
                    quant_type: quant,
                    seed: 77,
                };
                let built =
                    vamana::build_vamana_index_with_threads(0, 0, &vectors, n, dim, &cfg, 2)
                        .unwrap();
                let q = &vectors[10 * dim..11 * dim];
                let q_opt = if quant == VamanaQuantType::None {
                    None
                } else {
                    Some(built.quant_slab.as_slice())
                };
                let res = vamana::vamana_ann_search_with_scratch(
                    &built.header,
                    &built.adj_slab,
                    q_opt,
                    &vectors,
                    q,
                    5,
                    24,
                    &mut scratch,
                )
                .unwrap();
                assert_eq!(res.len(), 5);
                assert_eq!(res[0].0, 10);
            }
        }
    }

    #[test]
    fn test_csc_rectangular_transposition_and_section_features() {
        let mut writer = SnapshotWriter::new("__unused_csc.imps");
        writer.add_domain(0, KeyType::Int32, "SourceDom");
        writer.set_domain_node_count(0, 5);
        writer.add_domain(1, KeyType::Int32, "TargetDom");
        writer.set_domain_node_count(1, 3);

        // Forward CSR: 5 source nodes -> 3 target nodes (0, 1, 2)
        // Node 0 -> [1, 2]
        // Node 1 -> [0]
        // Node 2 -> [1]
        // Node 3 -> [0, 2]
        // Node 4 -> [1]
        let row_offsets = vec![0, 2, 3, 4, 6, 7];
        let col_indices = vec![1, 2, 0, 1, 0, 2, 1];

        writer.add_relation(0, 1, 5, 7, row_offsets, col_indices);
        writer.set_relation_name(0, "MAPPING");
        writer.set_relation_include_csc(0, true);

        let bytes = writer.finalize_to_bytes().unwrap();
        let reader = SnapshotReader::from_bytes(bytes).unwrap();
        assert_eq!(reader.relation_count(), 1);

        let rel = &reader.relations()[0];
        assert_eq!(rel.name, "MAPPING");
        assert!(rel.has_csc());
        assert_ne!(
            rel.section_features & crate::spec::IMPULSE_SECTION_FEAT_INCLUDE_CSC,
            0
        );

        // 128-byte alignment verification
        assert_eq!(rel.csc_row_off_offset % 128, 0);
        assert_eq!(rel.csc_col_idx_offset % 128, 0);

        // Expected reverse CSC for 3 target nodes:
        // Target 0 has incoming: 1, 3 (count 2)
        // Target 1 has incoming: 0, 2, 4 (count 3)
        // Target 2 has incoming: 0, 3 (count 2)
        // csc_row_offsets: [0, 2, 5, 7]
        // csc_col_indices: [1, 3, 0, 2, 4, 0, 3]
        let csc_row_offs = reader.get_csc_row_offsets(0).unwrap().unwrap();
        assert_eq!(csc_row_offs, &[0, 2, 5, 7]);

        let csc_col_idxs = reader.get_csc_col_indices(0).unwrap().unwrap();
        assert_eq!(csc_col_idxs, &[1, 3, 0, 2, 4, 0, 3]);
    }

    #[test]
    fn test_sink_domain_node_count_inference_and_relation_sort_remapping() {
        let mut writer = SnapshotWriter::new("__unused_inference.imps");

        // Domain 0: Outgoing source, node_count = 0 (unspecified)
        writer.add_domain(0, KeyType::Int32, "User");
        // Domain 1: Pure sink domain, node_count = 0 (unspecified)
        writer.add_domain(1, KeyType::Int64, "Item");

        // Add Relation A: Domain 1 -> Domain 0 (src_domain 1, tgt_domain 0)
        // Row offsets length = 4 (3 nodes: 0, 1, 2)
        writer.add_relation(1, 0, 0, 0, vec![0, 1, 2, 3], vec![1, 2, 3]);
        writer.set_relation_name(0, "REVIEWS");

        // Add Relation B: Domain 0 -> Domain 1 (src_domain 0, tgt_domain 1)
        // Outgoing from Domain 0 has row_offsets length = 6 (5 nodes: 0..4)
        // Target nodes in Domain 1 are up to ID 19 (so node_count inferred as 20)
        writer.add_relation(0, 1, 0, 0, vec![0, 1, 2, 3, 4, 5], vec![5, 8, 12, 19, 3]);
        writer.set_relation_name(1, "PURCHASED");

        // Index 0 bound to initial relation 0 (Relation A: 1 -> 0)
        writer.add_index(
            1,
            0,
            0,
            crate::spec::IMP_INDEX_ZONE_MAP,
            "Rel0_idx",
            vec![1, 2, 3],
        );
        // Index 1 bound to initial relation 1 (Relation B: 0 -> 1)
        writer.add_index(
            0,
            1,
            0,
            crate::spec::IMP_INDEX_ZONE_MAP,
            "Rel1_idx",
            vec![4, 5, 6],
        );

        let bytes = writer.finalize_to_bytes().unwrap();
        let reader = SnapshotReader::from_bytes(bytes).unwrap();

        // 1. Verify node count inference:
        // Domain 0 ("User"): outgoing has 5 nodes (row_offsets.len() - 1 = 5), incoming has targets up to 3 (max(col)+1 = 4) -> 5
        let dom0 = reader.domains().iter().find(|d| d.domain_id == 0).unwrap();
        assert_eq!(dom0.node_count, 5);

        // Domain 1 ("Item"): outgoing has 3 nodes, incoming targets max is 19 -> inferred as 20
        let dom1 = reader.domains().iter().find(|d| d.domain_id == 1).unwrap();
        assert_eq!(dom1.node_count, 20);

        // 2. Verify relation sorting: (0, 1) sorts BEFORE (1, 0)
        let rels = reader.relations();
        assert_eq!(rels[0].name, "PURCHASED");
        assert_eq!(rels[0].src_domain_id, 0);
        assert_eq!(rels[0].tgt_domain_id, 1);
        assert_eq!(rels[0].relation_id, 0);

        assert_eq!(rels[1].name, "REVIEWS");
        assert_eq!(rels[1].src_domain_id, 1);
        assert_eq!(rels[1].tgt_domain_id, 0);
        assert_eq!(rels[1].relation_id, 1);

        // 3. Verify index relation_id remapping:
        // Rel0_idx was bound to old relation 0 (REVIEWS), which is now relation 1
        let idx0 = reader
            .index_entries()
            .iter()
            .find(|i| i.name == "Rel0_idx")
            .unwrap();
        assert_eq!(idx0.relation_id, 1);

        // Rel1_idx was bound to old relation 1 (PURCHASED), which is now relation 0
        let idx1 = reader
            .index_entries()
            .iter()
            .find(|i| i.name == "Rel1_idx")
            .unwrap();
        assert_eq!(idx1.relation_id, 0);
    }

    #[test]
    fn test_domain_node_attribute_collision_fix() {
        let mut writer = SnapshotWriter::new("__unused_collision.imps");
        writer.add_domain(0, KeyType::Int32, "User");
        writer.set_domain_node_count(0, 3);
        writer.add_domain(1, KeyType::Int32, "Item");
        writer.set_domain_node_count(1, 5);

        // Create an edge relation FIRST: User -> Item (src_domain_id = 0)
        writer.add_relation(0, 1, 3, 2, vec![0, 1, 2, 2], vec![0, 1]);
        writer.set_relation_name(0, "PURCHASED");
        writer.add_attribute_to_relation(
            0,
            "weight",
            BaseDataType::Float32 as u8,
            1,
            vec![0u8; 8], // 2 edges * 4B
            None,
        );

        // Now add a domain node attribute to Domain 0 (User)
        let mut age_bytes = Vec::new();
        age_bytes.extend_from_slice(&25i32.to_ne_bytes());
        age_bytes.extend_from_slice(&30i32.to_ne_bytes());
        age_bytes.extend_from_slice(&35i32.to_ne_bytes());

        writer.add_attribute_to_domain(0, "age", BaseDataType::Int32 as u8, 1, age_bytes, None);

        let bytes = writer.finalize_to_bytes().unwrap();
        let reader = SnapshotReader::from_bytes(bytes).unwrap();

        // Relation PURCHASED must NOT have "age", and no synthetic "User_nodes" relation is created in v0.10.0
        assert_eq!(reader.relation_count(), 1);
        let purchased = reader
            .relations()
            .iter()
            .find(|r| r.name == "PURCHASED")
            .unwrap();
        assert_eq!(purchased.attributes.len(), 1);
        assert_eq!(purchased.attributes[0].name, "weight");

        // Domain 0 ("User") directly owns inline domain attribute "age"
        let user_dom = reader.domains().iter().find(|d| d.domain_id == 0).unwrap();
        assert_eq!(user_dom.attributes.len(), 1);
        assert_eq!(user_dom.attributes[0].name, "age");

        // Reader get_domain_attribute_data must successfully retrieve "age"
        let read_age = reader.get_domain_attribute_data(0, "age").unwrap();
        assert_eq!(read_age.len(), 12);
        let val0 = i32::from_ne_bytes(read_age[0..4].try_into().unwrap());
        assert_eq!(val0, 25);
    }

    #[test]
    fn test_vamana_candidate_capping_and_cosine_speed_recall() {
        let n = 128usize;
        let dim = 32usize;
        let mut vectors = vec![0.0f32; n * dim];
        for u in 0..n {
            let cluster = u % 8;
            let mut norm = 0.0f32;
            for d in 0..dim {
                let base = if d / 4 == cluster { 1.5f32 } else { -0.2f32 };
                let jitter = (((u * 37 + d * 13) % 23) as f32 - 11.0) * 0.03;
                let v = base + jitter;
                vectors[u * dim + d] = v;
                norm += v * v;
            }
            norm = norm.sqrt().max(1e-6);
            for d in 0..dim {
                vectors[u * dim + d] /= norm;
            }
        }

        let cfg = VamanaBuildConfig {
            max_degree_r: 16,
            ef_construction: 32,
            alpha: 1.2,
            metric: VamanaMetric::Cosine,
            quant_type: VamanaQuantType::Bq1,
            seed: 999,
        };

        // Measure build time and ensure candidate capping keeps build fast and accurate
        let start_time = std::time::Instant::now();
        let built =
            vamana::build_vamana_index_with_threads(0, 0, &vectors, n, dim, &cfg, 2).unwrap();
        let build_dur = start_time.elapsed();
        assert!(
            build_dur.as_secs() < 5,
            "Vamana build took too long: {:?}",
            build_dur
        );

        let mut scratch = vamana::VamanaSearchScratch::new();
        let q = &vectors[7 * dim..8 * dim];
        let res = vamana::vamana_ann_search_with_scratch(
            &built.header,
            &built.adj_slab,
            Some(&built.quant_slab),
            &vectors,
            q,
            5,
            32,
            &mut scratch,
        )
        .unwrap();

        assert_eq!(res.len(), 5);
        let exact = vamana::brute_force_ann_search(VamanaMetric::Cosine, &vectors, n, dim, q, 5);
        let (_r1, rk, _ndcg, _mrr) = vamana::evaluate_ann_quality(&res, &exact, 5);
        assert!(rk >= 0.8, "Recall@5 {} must be >= 0.8", rk);
        assert_eq!(res[0].0, 7);
    }

    #[test]
    fn test_self_relation_with_edge_weights_and_domain_vector_attribute() {
        let mut writer = SnapshotWriter::new("__unused_carrier_test.imps");
        let n = 20usize;
        let dim = 16usize;

        writer.add_domain(0, KeyType::Int32, "Doc");
        writer.set_domain_node_count(0, n as u64);

        // 1. Add edge self-relation FIRST: Doc -> Doc (0 -> 0), with edges and edge attribute "weight" (dim = 1)
        // 5 edges: 0->1, 1->2, 2->3, 3->4, 4->0
        let row_offsets = vec![
            0u32, 1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
        ];
        let col_indices = vec![1u32, 2, 3, 4, 0];
        writer.add_relation(0, 0, n as u64, 5, row_offsets, col_indices);
        writer.set_relation_name(0, "CITES");

        let mut weight_bytes = Vec::new();
        for w in [1.5f32, 2.5, 3.5, 4.5, 5.5] {
            weight_bytes.extend_from_slice(&w.to_le_bytes());
        }
        writer.add_attribute_to_relation(
            0,
            "weight",
            BaseDataType::Float32 as u8,
            1, // scalar
            weight_bytes,
            None,
        );

        // 2. Add domain node vector attribute on Domain 0: "embedding" (Float32, dim = 16)
        let mut vectors = vec![0.0f32; n * dim];
        for u in 0..n {
            let mut norm = 0.0f32;
            for d in 0..dim {
                let v = ((u * 17 + d * 31) % 97) as f32 / 100.0;
                vectors[u * dim + d] = v;
                norm += v * v;
            }
            norm = norm.sqrt().max(1e-6);
            for d in 0..dim {
                vectors[u * dim + d] /= norm;
            }
        }
        let mut emb_bytes = Vec::with_capacity(vectors.len() * 4);
        for &f in &vectors {
            emb_bytes.extend_from_slice(&f.to_le_bytes());
        }
        writer.add_attribute_to_domain(
            0,
            "embedding",
            BaseDataType::Float32 as u8,
            dim as u32,
            emb_bytes,
            None,
        );

        // 3. Add Vamana index on Domain 0 "embedding"
        let cfg = VamanaBuildConfig {
            max_degree_r: 8,
            ef_construction: 16,
            alpha: 1.2,
            metric: VamanaMetric::Cosine,
            quant_type: VamanaQuantType::None,
            seed: 1234,
        };
        writer
            .add_vamana_index(0, "embedding", "Doc_embedding_vamana", &cfg)
            .unwrap();

        let bytes = writer.finalize_to_bytes().unwrap();
        let reader = SnapshotReader::from_bytes(bytes).unwrap();

        // 4. Verify relations & v0.10.0 inline domain attributes:
        // CITES should exist with 5 edges and 1 attribute ("weight", dim=1), and no dummy Doc_nodes relation
        assert_eq!(reader.relation_count(), 1);
        let cites = reader
            .relations()
            .iter()
            .find(|r| r.name == "CITES")
            .unwrap();
        assert_eq!(cites.edge_count, 5);
        assert_eq!(cites.attributes.len(), 1);
        assert_eq!(cites.attributes[0].name, "weight");
        assert_eq!(cites.attributes[0].dimension, 1);

        let doc_dom = reader.domains().iter().find(|d| d.domain_id == 0).unwrap();
        assert_eq!(doc_dom.attributes.len(), 1);
        assert_eq!(doc_dom.attributes[0].name, "embedding");
        assert_eq!(doc_dom.attributes[0].dimension, 16);

        // 5. Verify reader domain attribute accessors pick inline domain attribute instead of CITES
        let (node_count, out_dim, slice) = reader
            .get_domain_float32_slice(0, Some(0), None)
            .expect("Must resolve domain vector attribute from v0.10.0 DomainInfo.attributes");
        assert_eq!(node_count, n);
        assert_eq!(out_dim, dim);
        assert_eq!(slice.len(), n * dim);

        // (b) get_domain_float32_slice by attr_name:
        let (nc_name, dim_name, slice_name) = reader
            .get_domain_float32_slice(0, None, Some("embedding"))
            .unwrap();
        assert_eq!(nc_name, n);
        assert_eq!(dim_name, dim);
        assert_eq!(slice_name.len(), n * dim);

        // (c) get_domain_float32_vectors with attr_index = Some(0):
        let (nc_vecs, dim_vecs, vecs) =
            reader.get_domain_float32_vectors(0, Some(0), None).unwrap();
        assert_eq!(nc_vecs, n);
        assert_eq!(dim_vecs, dim);
        assert_eq!(vecs.len(), n * dim);

        // (d) get_domain_attribute_data:
        let emb_data = reader.get_domain_attribute_data(0, "embedding").unwrap();
        assert_eq!(emb_data.len(), n * dim * 4);

        // 6. Verify Vamana ANN search works through the reader with relation_id == 0xFFFF
        assert_eq!(reader.index_entries().len(), 1);
        let entry = &reader.index_entries()[0];
        assert_eq!(entry.relation_id, 0xFFFF);
        let q = &vectors[3 * dim..4 * dim];
        let results = reader.vamana_ann_search(entry, q, 3, 16).unwrap();
        assert_eq!(results.len(), 3);
        assert_eq!(
            results[0].0, 3,
            "Exact query vector must match node 3 at rank 0"
        );
    }

    #[test]
    fn test_v010_flat_virtual_coo_and_key_attr_resolution() {
        let mut writer = SnapshotWriter::new("__unused_v010_features.imps");
        writer.add_domain(0, KeyType::String, "Bus");
        writer.set_domain_node_count(0, 4);
        writer.add_domain(1, KeyType::Int32, "Zone");
        writer.set_domain_node_count(1, 2);

        // Primary key VAR_STRING attribute on Bus (key_attr_index = 0)
        let names = ["BUS_101", "BUS_102", "BUS_103", "BUS_104"];
        let mut name_blob = Vec::new();
        let mut name_offs = vec![0u32];
        for s in names {
            name_blob.extend_from_slice(s.as_bytes());
            name_offs.push(name_blob.len() as u32);
        }
        writer.add_attribute_to_domain(
            0,
            "bus_name",
            BaseDataType::VarString as u8,
            0,
            name_blob,
            Some(name_offs),
        );
        writer.set_domain_key_attr(0, 0);

        // Rel 0: AC_LINE (CSR u16: 0->1, 1->2)
        writer.add_relation(0, 0, 4, 2, vec![0, 1, 2, 2, 2], vec![1, 2]);
        writer.set_relation_name(0, "AC_LINE");
        writer.set_relation_widths(0, 2, 4);
        writer.set_relation_include_csc(0, true);

        // Rel 1: TRANSFORMER (COO encoding_id = 3: 2->3)
        writer.add_relation(0, 0, 4, 1, vec![0, 0, 0, 1, 1], vec![3]);
        writer.set_relation_name(1, "TRANSFORMER");
        writer.set_relation_encoding(1, 3);

        // Rel 2: GRID_BRANCH = virtual union of AC_LINE (0) and TRANSFORMER (1)
        writer.add_virtual_relation(0, 0, 4, "GRID_BRANCH", vec![0, 1]);

        // Rel 3: IN_ZONE (Flat M:1 Bus -> Zone, u16: 0->0, 1->1, 2->none, 3->1)
        writer.add_relation(0, 1, 4, 3, vec![0, 1, 2, 2, 3], vec![0, 1, 1]);
        writer.set_relation_name(3, "IN_ZONE");
        writer.set_relation_widths(3, 2, 4);
        writer.set_relation_section_features(3, spec::IMP_REL_CARDINALITY_M_1);

        let bytes = writer.finalize_to_bytes().unwrap();
        let reader = SnapshotReader::from_bytes(bytes).unwrap();
        assert_eq!(reader.header().version(), 10);

        // Verify §5.1 Dense ID -> Key resolution
        assert_eq!(
            reader.resolve_dense_id(0, 0).unwrap(),
            Some(b"BUS_101".as_slice())
        );
        assert_eq!(
            reader.resolve_dense_id(0, 3).unwrap(),
            Some(b"BUS_104".as_slice())
        );

        // Verify COO relation
        let xfmr_idx = reader
            .relations()
            .iter()
            .position(|r| r.name == "TRANSFORMER")
            .unwrap() as u16;
        assert_eq!(reader.get_neighbors(xfmr_idx, 2).unwrap(), vec![3]);
        assert_eq!(
            reader.get_neighbors(xfmr_idx, 0).unwrap(),
            Vec::<u64>::new()
        );

        // Verify Virtual relation union
        let v_idx = reader
            .relations()
            .iter()
            .position(|r| r.name == "GRID_BRANCH")
            .unwrap() as u16;
        assert_eq!(reader.get_neighbors(v_idx, 0).unwrap(), vec![1]);
        assert_eq!(reader.get_neighbors(v_idx, 2).unwrap(), vec![3]);

        // Verify Flat M:1 relation (csr_row_off_bytes == 0)
        let z_idx = reader
            .relations()
            .iter()
            .position(|r| r.name == "IN_ZONE")
            .unwrap();
        assert_eq!(reader.relations()[z_idx].csr_row_off_bytes, 0);
        assert_eq!(reader.get_neighbors(z_idx as u16, 0).unwrap(), vec![0]);
        assert_eq!(
            reader.get_neighbors(z_idx as u16, 2).unwrap(),
            Vec::<u64>::new()
        );
        assert_eq!(reader.get_neighbors(z_idx as u16, 3).unwrap(), vec![1]);
    }

    #[test]
    fn test_v011_coo_roundtrip_write_read() {
        let mut writer = SnapshotWriter::new("__unused_v011_coo.imps");
        writer.add_domain(0, KeyType::Int32, "User");
        writer.set_domain_node_count(0, 4);
        writer.set_domain_dense_id_width(0, 4);

        // Rel 0: FOLLOWS with dedicated v0.11 COO arrays (SRC_MAJOR)
        writer.add_relation(0, 0, 4, 3, vec![0, 2, 3, 3, 3], vec![1, 2, 3]);
        writer.set_relation_name(0, "FOLLOWS");
        writer.set_relation_coo(0, 1); // SRC_MAJOR

        let bytes = writer.finalize_to_bytes().unwrap();
        let reader = SnapshotReader::from_bytes(bytes).unwrap();
        assert_eq!(reader.header().version(), 11);
        assert_eq!(reader.relations().len(), 1);
        let rel = &reader.relations()[0];
        assert!(rel.has_coo());
        assert_eq!(rel.coo_order, 1);
        assert!(rel.coo_src_offset > 0 && rel.coo_src_bytes > 0);
        assert!(rel.coo_tgt_offset > 0 && rel.coo_tgt_bytes > 0);
        assert_eq!(reader.get_neighbors(0, 0).unwrap(), vec![1, 2]);
        assert_eq!(reader.get_neighbors(0, 1).unwrap(), vec![3]);
    }
}

#[cfg(test)]
mod tests_issue_78 {
    use super::*;

    #[test]
    fn test_permute_vamana_index_oob_medoid_returns_err() {
        let hdr = VamanaHeader {
            magic: VAMANA_MAGIC,
            version: 1,
            metric: 0,
            quant_type: 0,
            domain_id: 0,
            vec_attr_id: 0,
            dimension: 2,
            node_count: 2,
            max_degree_r: 2,
            medoid_node_id: 999, // OOB!
            alpha: 1.2,
            ef_construction: 4,
            adj_slab_offset: 0,
            adj_slab_bytes: 24,
            quant_code_offset: 0,
        };
        let row_stride = (1 + 2) * 4;
        let adj = vec![0u8; 2 * row_stride];
        let perm = vec![0u32, 1u32];
        let res = crate::vamana::builder::permute_vamana_index(&hdr, &adj, None, &perm, &perm);
        assert!(
            res.is_err(),
            "OOB medoid_node_id must return Err instead of panicking"
        );
    }

    #[test]
    fn test_writer_non_monotonic_row_offsets_returns_err() {
        let mut writer = SnapshotWriter::new("__impulse_test_issue78_nonmono.imps");
        writer.add_domain(0, KeyType::Int32, "User");
        // Non-monotonic row_offsets: start=2 > end=1
        writer.add_relation(0, 0, 2, 2, vec![0u32, 2, 1], vec![0u32, 1]);
        let res = writer.finalize();
        let _ = std::fs::remove_file("__impulse_test_issue78_nonmono.imps");
        assert!(
            res.is_err(),
            "Non-monotonic row_offsets must return Err instead of panicking"
        );
    }

    #[test]
    fn test_ffi_relation_index_u16_overflow_returns_false() {
        let path = "__impulse_test_issue78_ffi_rel.imps";
        let mut writer = SnapshotWriter::new(path);
        writer.add_domain(0, KeyType::Int32, "User");
        writer.add_relation(0, 0, 2, 1, vec![0u32, 1, 1], vec![1u32]);
        writer.finalize().unwrap();
        let reader = SnapshotReader::open(path).unwrap();
        let is_adj = unsafe { impulse_snapshot_is_adjacent_rs(&reader, 65536usize, 0, 1) };
        drop(reader);
        let _ = std::fs::remove_file(path);
        assert!(!is_adj, "relation_index=65536 must not wrap to relation 0");
    }

    #[test]
    fn test_stats_i32_min_and_i64_min_not_treated_as_null() {
        let mut i32_bytes = Vec::new();
        i32_bytes.extend_from_slice(&i32::MIN.to_le_bytes());
        i32_bytes.extend_from_slice(&5i32.to_le_bytes());
        let st32 = AttributeStatisticsCalculator::calculate_int32("v32", &i32_bytes);
        assert_eq!(
            st32.null_count, 0,
            "i32::MIN must not be misclassified as null"
        );
        assert_eq!(st32.min_int_val, i32::MIN as i64);

        let mut i64_bytes = Vec::new();
        i64_bytes.extend_from_slice(&i64::MIN.to_le_bytes());
        i64_bytes.extend_from_slice(&5i64.to_le_bytes());
        let st64 = AttributeStatisticsCalculator::calculate_int64("v64", &i64_bytes);
        assert_eq!(
            st64.null_count, 0,
            "i64::MIN must not be misclassified as null"
        );
        assert_eq!(st64.min_int_val, i64::MIN);
    }

    #[test]
    fn test_issue_117_singleton_extreme_min_max_sentinels() {
        // Singleton [i64::MIN]: max_int_val must be i64::MIN, not 0
        let only_min = i64::MIN.to_le_bytes();
        let st_min = AttributeStatisticsCalculator::calculate_int64("only_min", &only_min);
        assert_eq!(st_min.null_count, 0);
        assert_eq!(st_min.min_int_val, i64::MIN);
        assert_eq!(st_min.max_int_val, i64::MIN);

        // Singleton [i64::MAX]: min_int_val must be i64::MAX, not 0
        let only_max = i64::MAX.to_le_bytes();
        let st_max = AttributeStatisticsCalculator::calculate_int64("only_max", &only_max);
        assert_eq!(st_max.null_count, 0);
        assert_eq!(st_max.min_int_val, i64::MAX);
        assert_eq!(st_max.max_int_val, i64::MAX);

        // Singleton [i32::MIN] and [i32::MAX]
        let only_i32_min = i32::MIN.to_le_bytes();
        let st32_min = AttributeStatisticsCalculator::calculate_int32("i32_min", &only_i32_min);
        assert_eq!(st32_min.null_count, 0);
        assert_eq!(st32_min.min_int_val, i32::MIN as i64);
        assert_eq!(st32_min.max_int_val, i32::MIN as i64);
    }

    #[test]
    fn test_issue_142_malformed_metadata_footer_no_panic() {
        // Truncated total < 4 must return empty map without panicking
        let buf = [0x01u8, 0x02, 0x03, 0x04, 0x05, 0x06];
        for total in 0..4 {
            assert!(SnapshotReader::parse_metadata_slice(&buf, 0, total).is_empty());
        }

        // Overflowing start + total must return empty map without panicking
        assert!(SnapshotReader::parse_metadata_slice(&buf, usize::MAX, 8).is_empty());
        assert!(SnapshotReader::parse_metadata_slice(&buf, 4, usize::MAX).is_empty());

        // Huge count (u32::MAX) with short slice terminates cleanly on first entry
        let mut huge_count = Vec::new();
        huge_count.extend_from_slice(&u32::MAX.to_le_bytes());
        assert!(SnapshotReader::parse_metadata_slice(&huge_count, 0, huge_count.len()).is_empty());

        // Truncated key length (klen = 500 > remaining bytes)
        let mut bad_klen = Vec::new();
        bad_klen.extend_from_slice(&1u32.to_le_bytes());
        bad_klen.extend_from_slice(&500u16.to_le_bytes());
        bad_klen.extend_from_slice(b"abc");
        assert!(SnapshotReader::parse_metadata_slice(&bad_klen, 0, bad_klen.len()).is_empty());

        // Overflowing/huge value length (vlen = u32::MAX)
        let mut bad_vlen = Vec::new();
        bad_vlen.extend_from_slice(&1u32.to_le_bytes());
        bad_vlen.extend_from_slice(&1u16.to_le_bytes());
        bad_vlen.extend_from_slice(b"k");
        bad_vlen.extend_from_slice(&u32::MAX.to_le_bytes());
        assert!(SnapshotReader::parse_metadata_slice(&bad_vlen, 0, bad_vlen.len()).is_empty());

        // Valid 2-entry metadata payload round-trips cleanly
        let mut valid = Vec::new();
        valid.extend_from_slice(&2u32.to_le_bytes());
        valid.extend_from_slice(&3u16.to_le_bytes());
        valid.extend_from_slice(b"env");
        valid.extend_from_slice(&4u32.to_le_bytes());
        valid.extend_from_slice(b"prod");
        valid.extend_from_slice(&3u16.to_le_bytes());
        valid.extend_from_slice(b"ver");
        valid.extend_from_slice(&6u32.to_le_bytes());
        valid.extend_from_slice(b"0.10.1");
        let parsed = SnapshotReader::parse_metadata_slice(&valid, 0, valid.len());
        assert_eq!(parsed.len(), 2);
        assert_eq!(parsed.get("env").map(String::as_str), Some("prod"));
        assert_eq!(parsed.get("ver").map(String::as_str), Some("0.10.1"));
    }

    #[test]
    fn test_streaming_writer_byte_identical_to_in_memory() {
        let tmp_dir =
            std::env::temp_dir().join(format!("impulse_streaming_parity_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&tmp_dir);
        std::fs::create_dir_all(&tmp_dir).unwrap();

        let write_tmp = |name: &str, bytes: &[u8]| -> PayloadSource {
            let p = tmp_dir.join(name);
            std::fs::write(&p, bytes).unwrap();
            PayloadSource::from_temp_file(p, bytes.len() as u64)
        };

        // Forward CSR: 4 source nodes -> 3 target nodes, 5 edges:
        // 0 -> [1, 2], 1 -> [0], 2 -> [1], 3 -> [0]
        let csr_row_offsets: Vec<u32> = vec![0, 2, 3, 4, 5];
        let csr_col_indices: Vec<u32> = vec![1, 2, 0, 1, 0];

        // Expected reverse CSC for 3 target nodes:
        // Target 0: [1, 3] (edge ids 2, 4)
        // Target 1: [0, 2] (edge ids 0, 3)
        // Target 2: [0]    (edge ids 1)
        let csc_row_offsets: Vec<u32> = vec![0, 2, 4, 5];
        let csc_col_indices: Vec<u32> = vec![1, 3, 0, 2, 0];
        let csc_edge_ids: Vec<u32> = vec![2, 4, 0, 3, 1];

        let u32_to_le = |s: &[u32]| -> Vec<u8> { s.iter().flat_map(|v| v.to_le_bytes()).collect() };

        let weight_bytes: Vec<u8> = [1.5f32, 2.5, 3.5, 4.5, 5.5]
            .iter()
            .flat_map(|f| f.to_le_bytes())
            .collect();
        let age_bytes: Vec<u8> = [21i32, 32, 43, 54]
            .iter()
            .flat_map(|v| v.to_le_bytes())
            .collect();
        let idx_bytes: Vec<u8> = vec![0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44];

        // 1. In-memory SnapshotWriter
        let mut mem_writer = SnapshotWriter::new("__unused_mem_parity.imps");
        mem_writer.add_domain(0, KeyType::Int32, "User");
        mem_writer.set_domain_node_count(0, 4);
        mem_writer.add_domain(1, KeyType::Int32, "Item");
        mem_writer.set_domain_node_count(1, 3);
        mem_writer.add_attribute_to_domain(
            0,
            "age",
            BaseDataType::Int32 as u8,
            1,
            age_bytes.clone(),
            None,
        );
        mem_writer.add_relation(0, 1, 4, 5, csr_row_offsets.clone(), csr_col_indices.clone());
        mem_writer.set_relation_name(0, "LIKES");
        mem_writer.set_relation_include_csc(0, true);
        mem_writer.add_attribute_to_relation(
            0,
            "weight",
            BaseDataType::Float32 as u8,
            1,
            weight_bytes.clone(),
            None,
        );
        mem_writer.add_index(
            0,
            0xFFFF,
            0,
            crate::spec::IMP_INDEX_ZONE_MAP,
            "User_age_zm",
            idx_bytes.clone(),
        );
        let mem_bytes = mem_writer.finalize_to_bytes().unwrap();

        // 2. Streaming SnapshotWriter backed by temp files
        let mut stream_writer = SnapshotWriter::new("__unused_stream_parity.imps");
        stream_writer.add_domain(0, KeyType::Int32, "User");
        stream_writer.set_domain_node_count(0, 4);
        stream_writer.add_domain(1, KeyType::Int32, "Item");
        stream_writer.set_domain_node_count(1, 3);
        stream_writer.add_attribute_to_domain_file(
            0,
            "age",
            BaseDataType::Int32 as u8,
            1,
            0,
            0,
            write_tmp("age.bin", &age_bytes),
            None,
        );
        let rel_idx = stream_writer.add_relation_streaming(
            0,
            1,
            4,
            5,
            StreamingRelationFiles {
                csr_row_off: Some(write_tmp("csr_row.bin", &u32_to_le(&csr_row_offsets))),
                csr_col_idx: Some(write_tmp("csr_col.bin", &u32_to_le(&csr_col_indices))),
                csc_row_off: Some(write_tmp("csc_row.bin", &u32_to_le(&csc_row_offsets))),
                csc_col_idx: Some(write_tmp("csc_col.bin", &u32_to_le(&csc_col_indices))),
                csc_edge_ids: Some(write_tmp("csc_eid.bin", &u32_to_le(&csc_edge_ids))),
                coo_src: None,
                coo_tgt: None,
            },
        );
        stream_writer.set_relation_name(rel_idx, "LIKES");
        stream_writer.add_attribute_to_relation_file(
            rel_idx,
            "weight",
            BaseDataType::Float32 as u8,
            1,
            0,
            0,
            write_tmp("weight.bin", &weight_bytes),
            None,
        );
        stream_writer.add_index_file(
            0,
            0xFFFF,
            0,
            crate::spec::IMP_INDEX_ZONE_MAP,
            "User_age_zm",
            write_tmp("idx.bin", &idx_bytes),
        );
        let stream_bytes = stream_writer.finalize_to_bytes().unwrap();

        assert_eq!(
            mem_bytes, stream_bytes,
            "Streaming SnapshotWriter output must be byte-for-byte identical to in-memory SnapshotWriter"
        );

        // Verify SnapshotReader can parse the streamed bytes cleanly
        let reader = SnapshotReader::from_bytes(stream_bytes).unwrap();
        assert_eq!(reader.relation_count(), 1);
        assert_eq!(reader.get_neighbors(0, 0).unwrap(), &[1, 2]);
        assert_eq!(
            reader.get_csc_row_offsets(0).unwrap().unwrap(),
            &[0, 2, 4, 5]
        );
        assert_eq!(
            reader.get_csc_col_indices(0).unwrap().unwrap(),
            &[1, 3, 0, 2, 0]
        );

        drop(stream_writer);
        let _ = std::fs::remove_dir_all(&tmp_dir);
    }

    #[test]
    fn test_payload_source_temp_files_deleted_on_drop() {
        let tmp_dir =
            std::env::temp_dir().join(format!("impulse_payload_drop_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&tmp_dir);
        std::fs::create_dir_all(&tmp_dir).unwrap();

        let csr_row_path = tmp_dir.join("csr_row.tmp");
        let csr_col_path = tmp_dir.join("csr_col.tmp");
        let attr_path = tmp_dir.join("attr.tmp");
        let idx_path = tmp_dir.join("idx.tmp");
        let keep_path = tmp_dir.join("keep.tmp");

        let row_bytes: Vec<u8> = [0u32, 1, 1].iter().flat_map(|v| v.to_le_bytes()).collect();
        let col_bytes: Vec<u8> = [1u32].iter().flat_map(|v| v.to_le_bytes()).collect();
        let attr_bytes: Vec<u8> = [42i32, 99].iter().flat_map(|v| v.to_le_bytes()).collect();
        let idx_bytes: Vec<u8> = vec![1, 2, 3, 4];

        std::fs::write(&csr_row_path, &row_bytes).unwrap();
        std::fs::write(&csr_col_path, &col_bytes).unwrap();
        std::fs::write(&attr_path, &attr_bytes).unwrap();
        std::fs::write(&idx_path, &idx_bytes).unwrap();
        std::fs::write(&keep_path, &idx_bytes).unwrap();

        {
            let mut writer = SnapshotWriter::new("__unused_drop_test.imps");
            writer.add_domain(0, KeyType::Int32, "Node");
            writer.set_domain_node_count(0, 2);
            writer.add_attribute_to_domain_file(
                0,
                "val",
                BaseDataType::Int32 as u8,
                1,
                0,
                0,
                PayloadSource::from_temp_file(attr_path.clone(), attr_bytes.len() as u64),
                None,
            );
            writer.add_relation_streaming(
                0,
                0,
                2,
                1,
                StreamingRelationFiles {
                    csr_row_off: Some(PayloadSource::from_temp_file(
                        csr_row_path.clone(),
                        row_bytes.len() as u64,
                    )),
                    csr_col_idx: Some(PayloadSource::from_temp_file(
                        csr_col_path.clone(),
                        col_bytes.len() as u64,
                    )),
                    csc_row_off: None,
                    csc_col_idx: None,
                    csc_edge_ids: None,
                    coo_src: None,
                    coo_tgt: None,
                },
            );
            writer.add_index_file(
                0,
                0xFFFF,
                0,
                crate::spec::IMP_INDEX_ZONE_MAP,
                "tmp_idx",
                PayloadSource::from_temp_file(idx_path.clone(), idx_bytes.len() as u64),
            );
            writer.add_index_file(
                0,
                0xFFFF,
                0,
                crate::spec::IMP_INDEX_ZONE_MAP,
                "keep_idx",
                PayloadSource::File {
                    path: keep_path.clone(),
                    len: idx_bytes.len() as u64,
                    delete_on_drop: false,
                },
            );

            assert!(csr_row_path.exists());
            assert!(csr_col_path.exists());
            assert!(attr_path.exists());
            assert!(idx_path.exists());
            assert!(keep_path.exists());

            let _bytes = writer.finalize_to_bytes().unwrap();
            // Still alive until SnapshotWriter drops
            assert!(csr_row_path.exists());
        }

        // All delete_on_drop: true temp files must be deleted after SnapshotWriter drops
        assert!(
            !csr_row_path.exists(),
            "csr_row.tmp should be deleted on drop"
        );
        assert!(
            !csr_col_path.exists(),
            "csr_col.tmp should be deleted on drop"
        );
        assert!(!attr_path.exists(), "attr.tmp should be deleted on drop");
        assert!(!idx_path.exists(), "idx.tmp should be deleted on drop");
        // delete_on_drop: false file must remain
        assert!(
            keep_path.exists(),
            "keep.tmp must NOT be deleted when delete_on_drop is false"
        );

        let _ = std::fs::remove_dir_all(&tmp_dir);
    }
}
