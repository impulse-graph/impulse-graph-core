use impulse_graph::spec::KeyType;
use impulse_graph::SnapshotReader;
use impulse_graph_tooling::commands::compile::{
    run_with_build_options, BuildOptions, DomainKeyIndex,
};
use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;

fn lookup_domain_index(reader: &SnapshotReader, domain_id: u16, key: &str) -> Option<u32> {
    let idx = reader
        .index_entries()
        .iter()
        .find(|e| e.name == "_domain_index" && e.domain_id == domain_id)?;
    let start = idx.data_offset as usize;
    let end = start + idx.data_bytes as usize;
    let data = &reader.as_bytes()[start..end];
    assert!(data.len() >= 32, "_domain_index payload too small");

    let key_count = u64::from_le_bytes(data[0..8].try_into().unwrap());
    let seed = u64::from_le_bytes(data[8..16].try_into().unwrap());
    let string_table_bytes = u32::from_le_bytes(data[16..20].try_into().unwrap()) as usize;
    assert_eq!(&data[20..32], &[0u8; 12]);

    let pool_start = 32;
    let pool_end = pool_start + string_table_bytes;
    let string_pool = &data[pool_start..pool_end];
    let table = &data[pool_end..];
    assert_eq!(table.len(), (key_count as usize) * 8);

    let mut h = 14695981039346656037_u64 ^ seed;
    for &b in key.as_bytes() {
        h ^= b as u64;
        h = h.wrapping_mul(1099511628211);
    }

    let mut slot = (h % key_count) as usize;
    let start_slot = slot;
    loop {
        let base = slot * 8;
        let k_off = u32::from_le_bytes(table[base..base + 4].try_into().unwrap()) as usize;
        let nid = u32::from_le_bytes(table[base + 4..base + 8].try_into().unwrap());
        if k_off == 0 {
            return None;
        }
        let nul_pos = string_pool[k_off..]
            .iter()
            .position(|&b| b == 0)
            .expect("missing NUL terminator in _domain_index string_pool");
        if &string_pool[k_off..k_off + nul_pos] == key.as_bytes() {
            return Some(nid);
        }
        slot = (slot + 1) % (key_count as usize);
        if slot == start_slot {
            return None;
        }
    }
}

fn unique_test_dir(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "impulse_streaming_test_{}_{}",
        name,
        std::process::id()
    ));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    dir
}

#[test]
fn test_domain_key_index_identity_numeric_and_strings() {
    // 1. IdentityDense fast path
    let mut idx = DomainKeyIndex::new_for_key_type(KeyType::Uint32);
    assert!(matches!(idx, DomainKeyIndex::IdentityDense { count: 0 }));
    assert_eq!(idx.get_or_insert_str("0"), 0);
    assert_eq!(idx.get_or_insert_str("1"), 1);
    assert_eq!(idx.get_or_insert_str("2"), 2);
    // Repeated lookup stays IdentityDense
    assert_eq!(idx.get_or_insert_str("1"), 1);
    assert_eq!(idx.get_or_insert_u64(0), 0);
    assert_eq!(idx.get_or_insert_u64(3), 3);
    assert!(matches!(idx, DomainKeyIndex::IdentityDense { count: 4 }));
    assert_eq!(idx.len(), 4);
    assert_eq!(idx.get_str("2"), Some(2));
    assert_eq!(idx.get_str("4"), None);

    // 2. Seamless promotion IdentityDense -> Numeric on gap / out-of-order ID
    // Contiguous 0..N-1 dense IDs must be strictly preserved!
    assert_eq!(idx.get_or_insert_str("100"), 4);
    assert!(matches!(idx, DomainKeyIndex::Numeric(_)));
    assert_eq!(idx.get_or_insert_str("50"), 5);
    assert_eq!(idx.get_or_insert_str("100"), 4);
    assert_eq!(idx.get_or_insert_str("0"), 0);
    assert_eq!(idx.get_or_insert_u64(999), 6);
    assert_eq!(idx.len(), 7);
    assert_eq!(idx.get_str("50"), Some(5));
    assert_eq!(idx.get_str("999"), Some(6));
    assert_eq!(idx.get_str("777"), None);

    // 3. Seamless promotion Numeric -> Strings on non-u64 key
    assert_eq!(idx.get_or_insert_str("-42"), 7);
    assert!(matches!(idx, DomainKeyIndex::Strings(_)));
    assert_eq!(idx.get_or_insert_str("100"), 4);
    assert_eq!(idx.get_or_insert_str("-42"), 7);
    assert_eq!(idx.len(), 8);

    // 4. Strings domain directly
    let mut sidx = DomainKeyIndex::new_for_key_type(KeyType::String);
    assert!(matches!(sidx, DomainKeyIndex::Strings(_)));
    assert_eq!(sidx.get_or_insert_str("alice"), 0);
    assert_eq!(sidx.get_or_insert_str("bob"), 1);
    assert_eq!(sidx.get_or_insert_str("alice"), 0);
    assert_eq!(sidx.len(), 2);
    assert_eq!(sidx.get_str("bob"), Some(1));
    assert_eq!(sidx.get_str("charlie"), None);
}

#[test]
fn test_forced_external_spill_mode_b_csr_csc_coo_and_int32_attr() {
    let dir = unique_test_dir("mode_b_spill");
    let scratch_root = dir.join("scratch");
    fs::create_dir_all(&scratch_root).unwrap();

    // Generate 400 weighted edges across 40 nodes in reverse/shuffled order to force multiple
    // external merge-sort runs with max_chunk_bytes_override = 512 (32 edges per 16B run -> ~13 runs).
    let mut csv_body = String::from("src,tgt,distance\n");
    let mut expected_edges: Vec<(u32, u32, i32)> = Vec::new();
    let num_nodes: u32 = 40;
    for i in 0..400u32 {
        let src = (39 - (i % num_nodes)) % num_nodes;
        let tgt = (src * 7 + i * 3 + 1) % num_nodes;
        let dist = ((src as i32) * 1000 + (tgt as i32) * 10 + (i as i32)) - 500;
        csv_body.push_str(&format!("{},{},{}\n", src, tgt, dist));
        expected_edges.push((src, tgt, dist));
    }

    let nodes_path = dir.join("nodes.csv");
    let mut nodes_csv = String::from("id\n");
    for n in 0..num_nodes {
        nodes_csv.push_str(&format!("{}\n", n));
    }
    fs::write(&nodes_path, nodes_csv).unwrap();

    let edges_path = dir.join("edges.csv");
    fs::write(&edges_path, csv_body).unwrap();

    let manifest_path = dir.join("manifest.json");
    let manifest = r#"{
        "version": "1.0",
        "domains": [
            { "id": 0, "name": "Intersection", "key_type": "uint32", "file": "nodes.csv", "id_column": "id" }
        ],
        "relations": [
            {
                "name": "ROAD",
                "src_domain": 0,
                "tgt_domain": 0,
                "file": "edges.csv",
                "src_column": "src",
                "tgt_column": "tgt",
                "include_csr": true,
                "include_csc": true,
                "include_coo": true,
                "attributes": [
                    { "name": "distance", "column": "distance", "type": "int32" }
                ]
            }
        ]
    }"#;
    fs::write(&manifest_path, manifest).unwrap();

    let out_path = dir.join("road_spill.imps");
    let opts = BuildOptions {
        scratch_dir: Some(scratch_root.clone()),
        memory_budget_mb: 16,
        max_chunk_bytes_override: Some(512), // 32 records per run -> forces >10 runs
        ..Default::default()
    };

    run_with_build_options(&manifest_path, &out_path, &opts).expect("streaming build failed");

    // Verify scratch_root has no leftover build subdirectories
    let leftover: Vec<_> = fs::read_dir(&scratch_root)
        .unwrap()
        .filter_map(|e| e.ok())
        .collect();
    assert!(
        leftover.is_empty(),
        "expected scratch dir to be cleaned up, found {:?}",
        leftover
    );

    // Open and validate with SnapshotReader
    let reader = SnapshotReader::open(&out_path).expect("open compiled snapshot");
    assert_eq!(reader.domain_count(), 1);
    assert_eq!(reader.relation_count(), 1);
    assert_eq!(reader.domains()[0].node_count, num_nodes as u64);

    let rel = &reader.relations()[0];
    assert_eq!(rel.edge_count, 400);

    // Build expected sorted CSR order
    expected_edges.sort_by_key(|&(s, t, d)| {
        let mut packed = [0u8; 8];
        packed[0..4].copy_from_slice(&d.to_le_bytes());
        (s, t, u64::from_le_bytes(packed))
    });

    // Verify CSR neighbors and aligned int32 distance attribute
    let dist_bytes = reader.get_attribute_data(0, 0).expect("distance attribute");
    assert_eq!(dist_bytes.len(), 400 * 4);

    let csr_rows = reader.get_row_offsets(0).expect("csr row offsets");
    let csr_cols = reader.get_col_indices(0).expect("csr col indices");
    assert_eq!(csr_rows.len(), (num_nodes as usize) + 1);
    assert_eq!(csr_cols.len(), 400);

    let mut flat_csr: Vec<(u32, u32, i32)> = Vec::new();
    for u in 0..num_nodes as usize {
        let start = csr_rows[u] as usize;
        let end = csr_rows[u + 1] as usize;
        for edge_idx in start..end {
            let v = csr_cols[edge_idx];
            let d = i32::from_le_bytes(
                dist_bytes[edge_idx * 4..edge_idx * 4 + 4]
                    .try_into()
                    .unwrap(),
            );
            flat_csr.push((u as u32, v, d));
        }
    }
    assert_eq!(flat_csr, expected_edges);

    // Verify CSC reverse neighbors match the transpose multiset
    let csc_rows = reader
        .get_csc_row_offsets(0)
        .expect("csc row offsets")
        .expect("csc row offsets present");
    let csc_cols = reader
        .get_csc_col_indices(0)
        .expect("csc col indices")
        .expect("csc col indices present");
    assert_eq!(csc_rows.len(), (num_nodes as usize) + 1);
    assert_eq!(csc_cols.len(), 400);

    let mut expected_in: HashMap<u32, Vec<u32>> = HashMap::new();
    for &(u, v, _) in &expected_edges {
        expected_in.entry(v).or_default().push(u);
    }
    for v in 0..num_nodes as usize {
        let start = csc_rows[v] as usize;
        let end = csc_rows[v + 1] as usize;
        let mut actual: Vec<u32> = csc_cols[start..end].to_vec();
        actual.sort_unstable();
        let mut exp = expected_in.remove(&(v as u32)).unwrap_or_default();
        exp.sort_unstable();
        assert_eq!(actual, exp, "CSC mismatch for target node {}", v);
    }

    // Verify streaming _domain_index binary layout and FNV-1a lookups
    for n in [0u32, 1, 17, 39] {
        let resolved = lookup_domain_index(&reader, 0, &n.to_string());
        assert_eq!(resolved, Some(n), "_domain_index lookup failed for {}", n);
    }
    assert_eq!(lookup_domain_index(&reader, 0, "99999"), None);

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn test_forced_external_spill_mode_a_and_multi_relation_padding() {
    let dir = unique_test_dir("mode_a_multi_rel");
    let scratch_root = dir.join("scratch");
    fs::create_dir_all(&scratch_root).unwrap();

    // Relation 0 uses sparse integer IDs (100, 200, 300, ...) with '#' comment header (SNAP style)
    let mut r0_txt = String::from("# Directed graph\n# FromNodeId ToNodeId\n");
    for i in 0..120u32 {
        let u = 1000 + ((i * 17) % 25) * 10;
        let v = 1000 + ((i * 31 + 7) % 25) * 10;
        r0_txt.push_str(&format!("{}\t{}\n", u, v));
    }
    fs::write(dir.join("r0.txt"), r0_txt).unwrap();

    // Relation 1 introduces 10 MORE nodes into domain 0 after Relation 0 was already scanned!
    // This verifies pad_row_offsets_file pads Relation 0's CSR & CSC row_offsets to final_node_count + 1.
    let mut r1_txt = String::new();
    for i in 0..10u32 {
        let u = 9000 + i;
        let v = 1000;
        r1_txt.push_str(&format!("{} {}\n", u, v));
    }
    fs::write(dir.join("r1.txt"), r1_txt).unwrap();

    let manifest_path = dir.join("manifest.json");
    let manifest = r#"{
        "version": "1.0",
        "domains": [
            { "id": 0, "name": "User", "key_type": "uint64" }
        ],
        "relations": [
            {
                "name": "FOLLOWS",
                "src_domain": 0,
                "tgt_domain": 0,
                "file": "r0.txt",
                "include_csr": true,
                "include_csc": true
            },
            {
                "name": "MENTIONS",
                "src_domain": 0,
                "tgt_domain": 0,
                "file": "r1.txt",
                "include_csr": true,
                "include_csc": true
            }
        ]
    }"#;
    fs::write(&manifest_path, manifest).unwrap();

    let out_path = dir.join("multi_rel_spill.imps");
    let opts = BuildOptions {
        scratch_dir: Some(scratch_root.clone()),
        memory_budget_mb: 16,
        max_chunk_bytes_override: Some(256), // 32 Mode A edges per run -> 4 runs
        ..Default::default()
    };

    run_with_build_options(&manifest_path, &out_path, &opts)
        .expect("multi-relation streaming build failed");

    let reader = SnapshotReader::open(&out_path).expect("open multi-rel snapshot");
    assert_eq!(reader.domain_count(), 1);
    assert_eq!(reader.relation_count(), 2);
    // 25 distinct nodes from r0 + 10 new nodes from r1 = 35 contiguous dense IDs (0..34)
    assert_eq!(reader.domains()[0].node_count, 35);
    assert_eq!(reader.relations()[0].edge_count, 120);
    assert_eq!(reader.relations()[1].edge_count, 10);

    // Every node 0..34 must be safely queryable on both relations without out-of-bounds
    let r0_rows = reader.get_row_offsets(0).unwrap();
    let r0_cols = reader.get_col_indices(0).unwrap();
    let r0_csc_rows = reader.get_csc_row_offsets(0).unwrap().unwrap();
    let r0_csc_cols = reader.get_csc_col_indices(0).unwrap().unwrap();
    assert_eq!(r0_rows.len(), 36);
    assert_eq!(r0_cols.len(), 120);
    assert_eq!(r0_csc_rows.len(), 36);
    assert_eq!(r0_csc_cols.len(), 120);
    assert_eq!(r0_rows[35], 120);
    assert_eq!(r0_csc_rows[35], 120);

    let r1_rows = reader.get_row_offsets(1).unwrap();
    let r1_cols = reader.get_col_indices(1).unwrap();
    let r1_csc_rows = reader.get_csc_row_offsets(1).unwrap().unwrap();
    let r1_csc_cols = reader.get_csc_col_indices(1).unwrap().unwrap();
    assert_eq!(r1_rows.len(), 36);
    assert_eq!(r1_cols.len(), 10);
    assert_eq!(r1_csc_rows.len(), 36);
    assert_eq!(r1_csc_cols.len(), 10);
    assert_eq!(r1_rows[35], 10);
    assert_eq!(r1_csc_rows[35], 10);

    // Verify streaming _domain_index resolves sparse keys from both relations into contiguous 0..35
    let mut seen_ids = std::collections::HashSet::new();
    for key in ["1000", "1170", "9000", "9009"] {
        let nid = lookup_domain_index(&reader, 0, key)
            .unwrap_or_else(|| panic!("key '{}' missing from _domain_index", key));
        assert!(nid < 35, "dense id {} out of contiguous range 0..35", nid);
        seen_ids.insert(nid);
    }
    assert_eq!(seen_ids.len(), 4);
    assert_eq!(lookup_domain_index(&reader, 0, "nonexistent"), None);

    let _ = fs::remove_dir_all(&dir);
}
