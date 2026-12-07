use std::collections::{BTreeSet, HashMap};
use std::ffi::{CStr, CString};
use std::fs;
use std::io::{Cursor, Write};
use std::os::raw::c_char;
use std::path::Path;
use std::ptr;
use std::sync::{Arc, Mutex};

use gbz::algorithms;
use gbz::headers::{GBZPayload, Header, Payload, SequencesPayload};
use gbz::support::{self, Chains, StringArray, Tags};
use gbz::{FullPathName, GBWTBuilder, Orientation, Pos, GBWT, GBZ, GENERIC_SAMPLE};
use gbz_base::{
    GBZBase, GraphInterface, GraphReference, HaplotypeOutput, PathIndex, SnarlOutput, Subgraph,
    SubgraphQuery,
};
use rusqlite::{Connection, OpenFlags};
use simple_sds::serialize::{Serialize, SerializeVersion};
use simple_sds::sparse_vector::SparseVector;

const SAMPLE_INTERVAL_BP: usize = 1024;

#[repr(C)]
pub struct BandageGbzPathInfo {
    pub sample: *const c_char,
    pub contig: *const c_char,
    pub haplotype: u32,
    pub fragment: u64,
    pub length_bp: u64,
    pub is_indexed: u8,
}

#[repr(C)]
pub struct BandageGbzPathList {
    pub items: *const BandageGbzPathInfo,
    pub count: usize,
}

#[repr(C)]
pub struct BandageGbzNode {
    pub id: u64,
    pub seq: *const c_char,
    pub seq_len: usize,
    pub hap_count: u64,
}

#[repr(C)]
pub struct BandageGbzEdge {
    pub from_id: u64,
    pub from_rev: u8,
    pub to_id: u64,
    pub to_rev: u8,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct BandageGbzWalkStep {
    pub node_id: u64,
    pub is_rev: u8,
}

#[repr(C)]
pub struct BandageGbzWalk {
    pub sample: *const c_char,
    pub contig: *const c_char,
    pub haplotype: u32,
    pub seq_start: u64,
    pub seq_end: u64,
    pub has_coords: u8,
    pub is_query_path: u8,
    pub weight: u64,
    pub step_offset: usize,
    pub step_count: usize,
}

#[repr(C)]
struct OwnedPathList {
    header: BandageGbzPathList,
    _c_samples: Vec<CString>,
    _c_contigs: Vec<CString>,
    _items: Vec<BandageGbzPathInfo>,
}

struct OwnedSubgraph {
    _seqs: Vec<CString>,
    _samples: Vec<CString>,
    _contigs: Vec<CString>,
    nodes: Vec<BandageGbzNode>,
    edges: Vec<BandageGbzEdge>,
    walks: Vec<BandageGbzWalk>,
    walk_steps: Vec<BandageGbzWalkStep>,
}

pub struct BandageGbzSubgraph {
    owned: OwnedSubgraph,
}

struct SampledPath {
    length_bp: usize,
    checkpoints: Vec<(usize, Pos)>,
}

struct InMemoryState {
    gbz: Arc<GBZ>,
    sampled_paths: Mutex<HashMap<usize, SampledPath>>,
    chains: Mutex<Option<Chains>>,
    path_index: Mutex<Option<Option<PathIndex>>>,
}

struct SqliteState {
    nodes_count: usize,
    paths_count: usize,
    db: Mutex<GBZBase>,
    read_conn: Mutex<Connection>,
}

enum SessionBackend {
    InMemory(InMemoryState),
    Sqlite(SqliteState),
}

pub struct BandageGbzSession {
    backend: SessionBackend,
}

fn set_err(err_out: *mut *mut c_char, msg: &str) {
    if !err_out.is_null() {
        let clean = msg.replace('\0', " ");
        if let Ok(cs) = CString::new(clean) {
            unsafe {
                *err_out = cs.into_raw();
            }
        }
    }
}

fn clear_err(err_out: *mut *mut c_char) {
    if !err_out.is_null() {
        unsafe {
            *err_out = ptr::null_mut();
        }
    }
}

unsafe fn cstr_to_opt_str<'a>(p: *const c_char) -> Option<&'a str> {
    if p.is_null() {
        return None;
    }
    let s = CStr::from_ptr(p).to_str().ok()?;
    if s.is_empty() {
        None
    } else {
        Some(s)
    }
}

fn parse_snarl_mode(mode: u32) -> SnarlOutput {
    match mode {
        1 => SnarlOutput::Contained,
        2 => SnarlOutput::Overlapping,
        _ => SnarlOutput::None,
    }
}

fn to_cstring_lossy(s: &str) -> CString {
    CString::new(s.as_bytes()).unwrap_or_else(|_| {
        let filtered: Vec<u8> = s.bytes().filter(|&b| b != 0).collect();
        CString::new(filtered).unwrap()
    })
}

fn clamp_u32(v: usize) -> u32 {
    v.min(u32::MAX as usize) as u32
}

fn path_length_for_inmemory(state: &InMemoryState, path_id: usize) -> usize {
    if let Ok(guard) = state.sampled_paths.lock() {
        if let Some(sp) = guard.get(&path_id) {
            return sp.length_bp;
        }
    }
    let gbz = &state.gbz;
    let index: &GBWT = gbz.as_ref().as_ref();
    let mut checkpoints = Vec::new();
    let mut bp = 0usize;
    let mut next_cp = 0usize;
    let seq_id = support::encode_path(path_id, Orientation::Forward);
    let mut pos = index.start(seq_id);
    while let Some(p) = pos {
        if bp >= next_cp {
            checkpoints.push((bp, p));
            next_cp = bp + SAMPLE_INTERVAL_BP;
        }
        let node_id = support::node_id(p.node);
        bp += gbz.sequence_len(node_id).unwrap_or(0);
        pos = index.forward(p);
    }
    let len = bp;
    if let Ok(mut guard) = state.sampled_paths.lock() {
        guard.insert(path_id, SampledPath { length_bp: len, checkpoints });
    }
    len
}

fn ensure_sampled_path(state: &InMemoryState, path_id: usize) -> Result<(), String> {
    let _ = path_length_for_inmemory(state, path_id);
    Ok(())
}

fn find_matching_inmemory_paths(
    gbz: &GBZ,
    sample_opt: Option<&str>,
    hap_opt: Option<usize>,
    contig: &str,
) -> Result<Vec<(usize, FullPathName)>, String> {
    let metadata = gbz.metadata().ok_or_else(|| "GBZ file does not contain path metadata".to_string())?;
    let contig_id = metadata
        .contig_id(contig)
        .ok_or_else(|| format!("Contig '{}' not found in GBZ metadata", contig))?;

    let mut candidates: Vec<(usize, FullPathName)> = Vec::new();
    for (path_id, pn) in metadata.path_iter().enumerate() {
        if pn.contig() != contig_id {
            continue;
        }
        let full = FullPathName::from_metadata(metadata, path_id)
            .ok_or_else(|| format!("Missing metadata for path {}", path_id))?;
        candidates.push((path_id, full));
    }
    if candidates.is_empty() {
        return Err(format!("No paths found for contig '{}'", contig));
    }

    let chosen_sample: String;
    let chosen_hap: usize;

    if let Some(sample) = sample_opt {
        let filtered: Vec<_> = candidates.iter().filter(|(_, f)| f.sample == sample).cloned().collect();
        if filtered.is_empty() {
            return Err(format!("No paths found for sample '{}' on contig '{}'", sample, contig));
        }
        chosen_sample = sample.to_string();
        if let Some(h) = hap_opt {
            if !filtered.iter().any(|(_, f)| f.haplotype == h) {
                return Err(format!("No path found for '{}#{}#{}'", sample, h, contig));
            }
            chosen_hap = h;
        } else if filtered.iter().any(|(_, f)| f.haplotype == 0) {
            chosen_hap = 0;
        } else {
            chosen_hap = filtered.iter().map(|(_, f)| f.haplotype).min().unwrap();
        }
    } else {
        let ref_samples: Vec<String> = gbz.reference_sample_names(true);
        let picked = ref_samples
            .iter()
            .find_map(|rs| {
                candidates
                    .iter()
                    .filter(|(_, f)| f.sample == *rs && hap_opt.map_or(true, |h| f.haplotype == h))
                    .min_by_key(|(_, f)| (f.haplotype, f.fragment))
                    .cloned()
            })
            .or_else(|| {
                candidates
                    .iter()
                    .filter(|(_, f)| hap_opt.map_or(true, |h| f.haplotype == h))
                    .min_by_key(|(_, f)| (f.haplotype, f.fragment, f.sample.clone()))
                    .cloned()
            })
            .ok_or_else(|| format!("No matching path for contig '{}'", contig))?;
        chosen_sample = picked.1.sample;
        chosen_hap = picked.1.haplotype;
    }

    let mut fragments: Vec<_> = candidates
        .into_iter()
        .filter(|(_, f)| f.sample == chosen_sample && f.haplotype == chosen_hap)
        .collect();
    fragments.sort_by_key(|(_, f)| f.fragment);
    Ok(fragments)
}

fn open_tuned_sqlite_readonly(db_path: &Path) -> Result<Connection, String> {
    let flags = OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_NO_MUTEX;
    let conn = Connection::open_with_flags(db_path, flags)
        .map_err(|e| format!("Failed to open SQLite DB '{}': {}", db_path.display(), e))?;
    let _ = conn.execute_batch(
        "PRAGMA mmap_size = 268435456; PRAGMA cache_size = -65536; PRAGMA temp_store = MEMORY;",
    );
    Ok(conn)
}

fn find_matching_sqlite_target(
    st: &SqliteState,
    sample_opt: Option<&str>,
    hap_opt: Option<usize>,
    contig: &str,
) -> Result<(FullPathName, bool), String> {
    let conn = st.read_conn.lock().unwrap();
    let mut rows: Vec<(String, usize, usize, bool)> = Vec::new();
    match (sample_opt, hap_opt) {
        (Some(sample), Some(hap)) => {
            let mut stmt = conn
                .prepare("SELECT sample, haplotype, fragment, is_indexed FROM Paths WHERE contig = ?1 AND sample = ?2 AND haplotype = ?3")
                .map_err(|e| format!("Failed to query Paths by contig: {}", e))?;
            let mapped = stmt
                .query_map((contig, sample, hap), |row| {
                    Ok((row.get(0)?, row.get(1)?, row.get(2)?, row.get(3)?))
                })
                .map_err(|e| format!("Failed to execute Paths query: {}", e))?;
            for item in mapped {
                rows.push(item.map_err(|e| format!("SQLite row read error: {}", e))?);
            }
        }
        (Some(sample), None) => {
            let mut stmt = conn
                .prepare("SELECT sample, haplotype, fragment, is_indexed FROM Paths WHERE contig = ?1 AND sample = ?2")
                .map_err(|e| format!("Failed to query Paths by contig: {}", e))?;
            let mapped = stmt
                .query_map((contig, sample), |row| {
                    Ok((row.get(0)?, row.get(1)?, row.get(2)?, row.get(3)?))
                })
                .map_err(|e| format!("Failed to execute Paths query: {}", e))?;
            for item in mapped {
                rows.push(item.map_err(|e| format!("SQLite row read error: {}", e))?);
            }
        }
        (None, Some(hap)) => {
            let mut stmt = conn
                .prepare("SELECT sample, haplotype, fragment, is_indexed FROM Paths WHERE contig = ?1 AND haplotype = ?2")
                .map_err(|e| format!("Failed to query Paths by contig: {}", e))?;
            let mapped = stmt
                .query_map((contig, hap), |row| {
                    Ok((row.get(0)?, row.get(1)?, row.get(2)?, row.get(3)?))
                })
                .map_err(|e| format!("Failed to execute Paths query: {}", e))?;
            for item in mapped {
                rows.push(item.map_err(|e| format!("SQLite row read error: {}", e))?);
            }
        }
        (None, None) => {
            let mut stmt = conn
                .prepare("SELECT sample, haplotype, fragment, is_indexed FROM Paths WHERE contig = ?1")
                .map_err(|e| format!("Failed to query Paths by contig: {}", e))?;
            let mapped = stmt
                .query_map((contig,), |row| {
                    Ok((row.get(0)?, row.get(1)?, row.get(2)?, row.get(3)?))
                })
                .map_err(|e| format!("Failed to execute Paths query: {}", e))?;
            for item in mapped {
                rows.push(item.map_err(|e| format!("SQLite row read error: {}", e))?);
            }
        }
    }
    drop(conn);

    if rows.is_empty() {
        return Err(format!("Contig '{}' not found in GBZ-base Paths table", contig));
    }

    let picked = if let Some(sample) = sample_opt {
        rows.iter()
            .filter(|(s, h, _, _)| s == sample && hap_opt.map_or(true, |req_h| *h == req_h))
            .max_by_key(|(_, h, f, idx)| (*idx as u8, std::cmp::Reverse(*h), std::cmp::Reverse(*f)))
            .cloned()
            .ok_or_else(|| format!("Path '{}#{}' not found on contig '{}'", sample, hap_opt.map(|h| h.to_string()).unwrap_or_else(|| "*".into()), contig))?
    } else {
        rows.iter()
            .filter(|(_, h, _, idx)| *idx && hap_opt.map_or(true, |req_h| *h == req_h))
            .min_by_key(|(s, h, f, _)| (s != GENERIC_SAMPLE, *h, *f, s.clone()))
            .or_else(|| {
                rows.iter()
                    .filter(|(_, h, _, _)| hap_opt.map_or(true, |req_h| *h == req_h))
                    .min_by_key(|(s, h, f, _)| (*h, *f, s.clone()))
            })
            .cloned()
            .ok_or_else(|| format!("No path matching contig '{}'", contig))?
    };

    let is_indexed = picked.3;
    let target = FullPathName {
        sample: picked.0,
        contig: contig.to_string(),
        haplotype: picked.1,
        fragment: picked.2,
    };
    Ok((target, is_indexed))
}

fn parse_walk_line_steps(walk_str: &str) -> Vec<BandageGbzWalkStep> {
    let bytes = walk_str.as_bytes();
    let mut steps = Vec::new();
    let mut i = 0usize;
    while i < bytes.len() {
        let is_rev = match bytes[i] {
            b'>' => 0u8,
            b'<' => 1u8,
            _ => {
                i += 1;
                continue;
            }
        };
        i += 1;
        let start = i;
        while i < bytes.len() && bytes[i].is_ascii_digit() {
            i += 1;
        }
        if i > start {
            if let Ok(id_str) = std::str::from_utf8(&bytes[start..i]) {
                if let Ok(node_id) = id_str.parse::<u64>() {
                    steps.push(BandageGbzWalkStep { node_id, is_rev });
                }
            }
        }
    }
    steps
}

struct ParsedWalk {
    sample: String,
    haplotype: u32,
    contig: String,
    seq_start: u64,
    seq_end: u64,
    has_coords: bool,
    is_query_path: bool,
    weight: u64,
    steps: Vec<BandageGbzWalkStep>,
}

struct WalkLineParser {
    line_buf: Vec<u8>,
    discard_line: bool,
    parsed_walks: Vec<ParsedWalk>,
    local_node_hits: HashMap<u64, u64>,
}

impl WalkLineParser {
    fn new() -> Self {
        Self {
            line_buf: Vec::new(),
            discard_line: false,
            parsed_walks: Vec::new(),
            local_node_hits: HashMap::new(),
        }
    }

    fn process_completed_line(&mut self) {
        if self.discard_line || !self.line_buf.starts_with(b"W\t") {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        }
        let line = String::from_utf8_lossy(&self.line_buf);
        let mut fields = line.trim_end_matches(&['\r', '\n'][..]).split('\t');
        let _rec = fields.next();
        let Some(sample_s) = fields.next() else {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        };
        let Some(hap_s) = fields.next() else {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        };
        let Some(contig_s) = fields.next() else {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        };
        let Some(start_s) = fields.next() else {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        };
        let Some(end_s) = fields.next() else {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        };
        let Some(walk_s) = fields.next() else {
            self.line_buf.clear();
            self.discard_line = false;
            return;
        };

        let sample = sample_s.to_string();
        let haplotype = hap_s.parse::<u32>().unwrap_or(0);
        let contig = contig_s.to_string();
        let (seq_start, has_start) = if start_s == "*" {
            (0u64, false)
        } else {
            (start_s.parse::<u64>().unwrap_or(0), true)
        };
        let (seq_end, has_end) = if end_s == "*" {
            (0u64, false)
        } else {
            (end_s.parse::<u64>().unwrap_or(0), true)
        };
        let mut weight = 1u64;
        for tag in fields {
            if let Some(rest) = tag.strip_prefix("WT:i:") {
                if let Ok(w) = rest.parse::<u64>() {
                    weight = w.max(1);
                }
            }
        }
        let steps = parse_walk_line_steps(walk_s);
        for st in &steps {
            *self.local_node_hits.entry(st.node_id).or_insert(0) += weight;
        }
        let is_ref_from_gfa = sample != "unknown";
        self.parsed_walks.push(ParsedWalk {
            sample,
            haplotype,
            contig,
            seq_start,
            seq_end,
            has_coords: has_start && has_end,
            is_query_path: is_ref_from_gfa,
            weight,
            steps,
        });

        self.line_buf.clear();
        self.discard_line = false;
    }

    fn finish(mut self) -> (Vec<ParsedWalk>, HashMap<u64, u64>) {
        if !self.line_buf.is_empty() || self.discard_line {
            self.process_completed_line();
        }
        (self.parsed_walks, self.local_node_hits)
    }
}

impl Write for WalkLineParser {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        let mut start = 0usize;
        while start < buf.len() {
            let chunk = &buf[start..];
            if let Some(nl) = chunk.iter().position(|&b| b == b'\n') {
                if !self.discard_line {
                    let seg = &chunk[..nl];
                    if self.line_buf.is_empty() {
                        if seg.starts_with(b"W\t") {
                            self.line_buf.extend_from_slice(seg);
                        } else {
                            self.discard_line = true;
                        }
                    } else {
                        self.line_buf.extend_from_slice(seg);
                    }
                }
                self.process_completed_line();
                start += nl + 1;
            } else {
                if !self.discard_line {
                    if self.line_buf.is_empty() && chunk.len() >= 2 && !chunk.starts_with(b"W\t") {
                        self.discard_line = true;
                    } else {
                        self.line_buf.extend_from_slice(chunk);
                        if self.line_buf.len() >= 2 && !self.line_buf.starts_with(b"W\t") {
                            self.line_buf.clear();
                            self.discard_line = true;
                        }
                    }
                }
                break;
            }
        }
        Ok(buf.len())
    }

    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

fn subgraph_to_owned(sub: &Subgraph, gbz_opt: Option<&GBZ>) -> Result<OwnedSubgraph, String> {
    let mut walk_parser = WalkLineParser::new();
    sub.write_gfa(&mut walk_parser, false)
        .map_err(|e| format!("Failed to serialize subgraph walks: {}", e))?;
    let (parsed_walks, local_node_hits) = walk_parser.finish();

    let mut owned_seqs = Vec::with_capacity(sub.nodes());
    let mut owned_nodes = Vec::with_capacity(sub.nodes());
    let mut owned_edges = Vec::new();

    for node_id in sub.node_iter() {
        let seq_bytes = sub.sequence(node_id).unwrap_or(b"");
        let seq_str = std::str::from_utf8(seq_bytes).unwrap_or("");
        let c_seq = to_cstring_lossy(seq_str);
        let seq_ptr = c_seq.as_ptr();
        let seq_len = c_seq.as_bytes().len();
        owned_seqs.push(c_seq);

        let hap_count = if let Some(gbz) = gbz_opt {
            gbz.search_state(node_id, Orientation::Forward)
                .map(|s| s.len() as u64)
                .unwrap_or(1)
                .max(1)
        } else {
            local_node_hits.get(&(node_id as u64)).copied().unwrap_or(1).max(1)
        };

        owned_nodes.push(BandageGbzNode {
            id: node_id as u64,
            seq: seq_ptr,
            seq_len,
            hap_count,
        });

        for from_o in [Orientation::Forward, Orientation::Reverse] {
            if let Some(succs) = sub.successors(node_id, from_o) {
                for (to_id, to_o) in succs {
                    if support::edge_is_canonical((node_id, from_o), (to_id, to_o)) {
                        owned_edges.push(BandageGbzEdge {
                            from_id: node_id as u64,
                            from_rev: u8::from(from_o == Orientation::Reverse),
                            to_id: to_id as u64,
                            to_rev: u8::from(to_o == Orientation::Reverse),
                        });
                    }
                }
            }
        }
    }

    let mut owned_samples = Vec::with_capacity(parsed_walks.len());
    let mut owned_contigs = Vec::with_capacity(parsed_walks.len());
    let mut owned_walks = Vec::with_capacity(parsed_walks.len());
    let mut owned_steps = Vec::new();

    for w in parsed_walks {
        let cs = to_cstring_lossy(&w.sample);
        let cc = to_cstring_lossy(&w.contig);
        let s_ptr = cs.as_ptr();
        let c_ptr = cc.as_ptr();
        owned_samples.push(cs);
        owned_contigs.push(cc);
        let step_offset = owned_steps.len();
        let step_count = w.steps.len();
        owned_steps.extend(w.steps);
        owned_walks.push(BandageGbzWalk {
            sample: s_ptr,
            contig: c_ptr,
            haplotype: w.haplotype,
            seq_start: w.seq_start,
            seq_end: w.seq_end,
            has_coords: u8::from(w.has_coords),
            is_query_path: u8::from(w.is_query_path),
            weight: w.weight,
            step_offset,
            step_count,
        });
    }

    Ok(OwnedSubgraph {
        _seqs: owned_seqs,
        _samples: owned_samples,
        _contigs: owned_contigs,
        nodes: owned_nodes,
        edges: owned_edges,
        walks: owned_walks,
        walk_steps: owned_steps,
    })
}

fn trace_inmemory_query_walk_spans(
    state: &InMemoryState,
    sub: &Subgraph,
    fragments: &[(usize, FullPathName, Pos, usize)],
    window_end_margin_bp: u64,
) -> Vec<(FullPathName, u64, u64, Vec<BandageGbzWalkStep>)> {
    let gbz = &state.gbz;
    let index: &GBWT = gbz.as_ref().as_ref();
    let mut out = Vec::new();

    for &(_path_id, ref full_name, start_seed_pos, start_seed_bp) in fragments {
        // Walk backward from start_seed_pos while still inside the subgraph so context flank on the left is included.
        let mut head_pos = start_seed_pos;
        let mut head_bp = start_seed_bp;
        while let Some(prev) = index.backward(head_pos) {
            let nid = support::node_id(prev.node);
            if !sub.has_node(nid) {
                break;
            }
            let nlen = gbz.sequence_len(nid).unwrap_or(0);
            head_bp = head_bp.saturating_sub(nlen);
            head_pos = prev;
        }

        // Now walk forward until we leave both the subgraph and the right margin.
        let mut cur_bp = full_name.fragment as u64 + head_bp as u64;
        let mut pos_opt = Some(head_pos);
        let mut active_start: Option<u64> = None;
        let mut active_steps: Vec<BandageGbzWalkStep> = Vec::new();
        while let Some(pos) = pos_opt {
            let nid = support::node_id(pos.node);
            let orient = support::node_orientation(pos.node);
            let nlen = gbz.sequence_len(nid).unwrap_or(0) as u64;
            if sub.has_node(nid) {
                if active_start.is_none() {
                    active_start = Some(cur_bp);
                }
                active_steps.push(BandageGbzWalkStep {
                    node_id: nid as u64,
                    is_rev: u8::from(orient == Orientation::Reverse),
                });
            } else {
                if let Some(start_bp) = active_start.take() {
                    if !active_steps.is_empty() {
                        out.push((full_name.clone(), start_bp, cur_bp, std::mem::take(&mut active_steps)));
                    }
                }
                if cur_bp > window_end_margin_bp {
                    break;
                }
            }
            cur_bp += nlen;
            pos_opt = index.forward(pos);
        }
        if let Some(start_bp) = active_start.take() {
            if !active_steps.is_empty() {
                out.push((full_name.clone(), start_bp, cur_bp, active_steps));
            }
        }
    }
    out
}

fn walk_steps_match_fwd_or_rev(slice: &[BandageGbzWalkStep], target: &[BandageGbzWalkStep]) -> bool {
    if slice.len() != target.len() {
        return false;
    }
    let fwd = slice
        .iter()
        .zip(target.iter())
        .all(|(a, b)| a.node_id == b.node_id && a.is_rev == b.is_rev);
    if fwd {
        return true;
    }
    slice
        .iter()
        .zip(target.iter().rev())
        .all(|(a, b)| a.node_id == b.node_id && a.is_rev == 1 - b.is_rev)
}

fn apply_traced_query_walks(
    mut owned: OwnedSubgraph,
    traced: Vec<(FullPathName, u64, u64, Vec<BandageGbzWalkStep>)>,
) -> OwnedSubgraph {
    if traced.is_empty() {
        return owned;
    }

    let mut matched_walk_indices: BTreeSet<usize> = BTreeSet::new();
    for (t_name, _, _, t_steps) in &traced {
        let t_hap = clamp_u32(t_name.haplotype);
        for (wi, w) in owned.walks.iter().enumerate() {
            if matched_walk_indices.contains(&wi) {
                continue;
            }
            let w_sample = owned._samples[wi].to_string_lossy();
            let w_contig = owned._contigs[wi].to_string_lossy();
            let same_identity = w_sample == "unknown"
                || (w_sample == t_name.sample && w.haplotype == t_hap && w_contig == t_name.contig);
            if !same_identity {
                continue;
            }
            let slice = &owned.walk_steps[w.step_offset..w.step_offset + w.step_count];
            if walk_steps_match_fwd_or_rev(slice, t_steps) {
                matched_walk_indices.insert(wi);
                break;
            }
        }
    }

    let old_walks = std::mem::take(&mut owned.walks);
    let old_steps = std::mem::take(&mut owned.walk_steps);
    let old_samples = std::mem::take(&mut owned._samples);
    let old_contigs = std::mem::take(&mut owned._contigs);
    let mut new_samples = Vec::with_capacity(traced.len() + old_walks.len());
    let mut new_contigs = Vec::with_capacity(traced.len() + old_walks.len());
    let mut new_walks = Vec::with_capacity(traced.len() + old_walks.len());
    let mut new_steps = Vec::with_capacity(old_steps.len());

    for (name, s_bp, e_bp, steps) in traced {
        let cs = to_cstring_lossy(&name.sample);
        let cc = to_cstring_lossy(&name.contig);
        let s_ptr = cs.as_ptr();
        let c_ptr = cc.as_ptr();
        new_samples.push(cs);
        new_contigs.push(cc);
        let step_offset = new_steps.len();
        let step_count = steps.len();
        new_steps.extend(steps);
        new_walks.push(BandageGbzWalk {
            sample: s_ptr,
            contig: c_ptr,
            haplotype: clamp_u32(name.haplotype),
            seq_start: s_bp,
            seq_end: e_bp,
            has_coords: 1,
            is_query_path: 1,
            weight: 1,
            step_offset,
            step_count,
        });
    }

    for (wi, ((w, cs), cc)) in old_walks
        .into_iter()
        .zip(old_samples.into_iter())
        .zip(old_contigs.into_iter())
        .enumerate()
    {
        if matched_walk_indices.contains(&wi) {
            continue;
        }
        let s_ptr = cs.as_ptr();
        let c_ptr = cc.as_ptr();
        new_samples.push(cs);
        new_contigs.push(cc);
        let step_offset = new_steps.len();
        new_steps.extend_from_slice(&old_steps[w.step_offset..w.step_offset + w.step_count]);
        new_walks.push(BandageGbzWalk {
            sample: s_ptr,
            contig: c_ptr,
            haplotype: w.haplotype,
            seq_start: w.seq_start,
            seq_end: w.seq_end,
            has_coords: w.has_coords,
            is_query_path: w.is_query_path,
            weight: w.weight,
            step_offset,
            step_count: w.step_count,
        });
    }

    owned._samples = new_samples;
    owned._contigs = new_contigs;
    owned.walks = new_walks;
    owned.walk_steps = new_steps;
    owned
}

#[no_mangle]
pub extern "C" fn bgz_ffi_abi_version() -> u32 {
    1
}

#[no_mangle]
pub extern "C" fn bgz_string_free(s: *mut c_char) {
    if !s.is_null() {
        unsafe {
            drop(CString::from_raw(s));
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_open(path: *const c_char, err_out: *mut *mut c_char) -> *mut BandageGbzSession {
    clear_err(err_out);
    let path_str = match unsafe { cstr_to_opt_str(path) } {
        Some(s) => s,
        None => {
            set_err(err_out, "Empty path passed to bgz_open");
            return ptr::null_mut();
        }
    };
    let path_ref = Path::new(path_str);
    if !path_ref.exists() {
        set_err(err_out, &format!("File does not exist: {}", path_str));
        return ptr::null_mut();
    }

    if GBZ::is_gbz(path_ref) {
        match simple_sds::serialize::load_from::<GBZ, _>(path_ref) {
            Ok(gbz) => {
                let sess = Box::new(BandageGbzSession {
                    backend: SessionBackend::InMemory(InMemoryState {
                        gbz: Arc::new(gbz),
                        sampled_paths: Mutex::new(HashMap::new()),
                        chains: Mutex::new(None),
                        path_index: Mutex::new(None),
                    }),
                });
                Box::into_raw(sess)
            }
            Err(e) => {
                set_err(err_out, &format!("Failed to load GBZ '{}': {}", path_str, e));
                ptr::null_mut()
            }
        }
    } else {
        match GBZBase::open(path_ref) {
            Ok(db) => {
                let nodes_count = db.nodes();
                let paths_count = db.paths();
                let read_conn = match open_tuned_sqlite_readonly(path_ref) {
                    Ok(c) => c,
                    Err(e) => {
                        set_err(err_out, &e);
                        return ptr::null_mut();
                    }
                };
                let sess = Box::new(BandageGbzSession {
                    backend: SessionBackend::Sqlite(SqliteState {
                        nodes_count,
                        paths_count,
                        db: Mutex::new(db),
                        read_conn: Mutex::new(read_conn),
                    }),
                });
                Box::into_raw(sess)
            }
            Err(e) => {
                set_err(err_out, &format!("Failed to open GBZ / GBZ-base file '{}': {}", path_str, e));
                ptr::null_mut()
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_close(session: *mut BandageGbzSession) {
    if !session.is_null() {
        unsafe {
            drop(Box::from_raw(session));
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_is_sqlite(session: *const BandageGbzSession) -> u8 {
    if session.is_null() {
        return 0;
    }
    let s = unsafe { &*session };
    u8::from(matches!(s.backend, SessionBackend::Sqlite(_)))
}

#[no_mangle]
pub extern "C" fn bgz_total_nodes(session: *const BandageGbzSession) -> u64 {
    if session.is_null() {
        return 0;
    }
    let s = unsafe { &*session };
    match &s.backend {
        SessionBackend::InMemory(st) => st.gbz.nodes() as u64,
        SessionBackend::Sqlite(st) => st.nodes_count as u64,
    }
}

#[no_mangle]
pub extern "C" fn bgz_total_paths(session: *const BandageGbzSession) -> u64 {
    if session.is_null() {
        return 0;
    }
    let s = unsafe { &*session };
    match &s.backend {
        SessionBackend::InMemory(st) => st.gbz.paths() as u64,
        SessionBackend::Sqlite(st) => st.paths_count as u64,
    }
}

#[no_mangle]
pub extern "C" fn bgz_list_paths(
    session: *mut BandageGbzSession,
    err_out: *mut *mut c_char,
) -> *const BandageGbzPathList {
    clear_err(err_out);
    if session.is_null() {
        set_err(err_out, "Null session passed to bgz_list_paths");
        return ptr::null();
    }
    let s = unsafe { &*session };
    let mut rows: Vec<(String, String, u32, u64, u64, u8)> = Vec::new();

    match &s.backend {
        SessionBackend::InMemory(st) => {
            let gbz = &st.gbz;
            let Some(meta) = gbz.metadata() else {
                set_err(err_out, "GBZ graph has no path metadata");
                return ptr::null();
            };
            let ref_ids: BTreeSet<usize> = gbz.reference_sample_ids(true).into_iter().collect();
            let compute_lengths = gbz.nodes() <= 100_000 && meta.paths() <= 512;
            for path_id in 0..meta.paths() {
                if let Some(full) = FullPathName::from_metadata(meta, path_id) {
                    let pn = meta.path(path_id).unwrap();
                    let is_ref = ref_ids.contains(&pn.sample());
                    let length_bp = if compute_lengths {
                        path_length_for_inmemory(st, path_id) as u64
                    } else {
                        0
                    };
                    rows.push((
                        full.sample,
                        full.contig,
                        clamp_u32(full.haplotype),
                        full.fragment as u64,
                        length_bp,
                        if is_ref { 2 } else { 1 },
                    ));
                }
            }
        }
        SessionBackend::Sqlite(st) => {
            let conn = st.read_conn.lock().unwrap();
            let mut stmt = match conn.prepare(
                "SELECT sample, contig, haplotype, fragment, is_indexed FROM Paths ORDER BY handle",
            ) {
                Ok(st) => st,
                Err(e) => {
                    set_err(err_out, &format!("Failed to query Paths: {}", e));
                    return ptr::null();
                }
            };
            let mapped = stmt.query_map((), |row| {
                let sample: String = row.get(0)?;
                let contig: String = row.get(1)?;
                let haplotype: u32 = row.get(2)?;
                let fragment: u64 = row.get(3)?;
                let is_indexed: bool = row.get(4)?;
                Ok((sample, contig, haplotype, fragment, 0u64, u8::from(is_indexed)))
            });
            match mapped {
                Ok(iter) => {
                    for r in iter {
                        match r {
                            Ok(val) => rows.push(val),
                            Err(e) => {
                                set_err(err_out, &format!("Row read error: {}", e));
                                return ptr::null();
                            }
                        }
                    }
                }
                Err(e) => {
                    set_err(err_out, &format!("Query execution error: {}", e));
                    return ptr::null();
                }
            }
        }
    }

    let mut c_samples = Vec::with_capacity(rows.len());
    let mut c_contigs = Vec::with_capacity(rows.len());
    let mut items = Vec::with_capacity(rows.len());
    for (sample, contig, haplotype, fragment, length_bp, is_indexed) in rows {
        let cs = to_cstring_lossy(&sample);
        let cc = to_cstring_lossy(&contig);
        let s_ptr = cs.as_ptr();
        let c_ptr = cc.as_ptr();
        c_samples.push(cs);
        c_contigs.push(cc);
        items.push(BandageGbzPathInfo {
            sample: s_ptr,
            contig: c_ptr,
            haplotype,
            fragment,
            length_bp,
            is_indexed,
        });
    }
    let items_ptr = items.as_ptr();
    let count = items.len();
    let owned = Box::new(OwnedPathList {
        header: BandageGbzPathList { items: items_ptr, count },
        _c_samples: c_samples,
        _c_contigs: c_contigs,
        _items: items,
    });
    Box::into_raw(owned) as *const BandageGbzPathList
}

#[no_mangle]
pub extern "C" fn bgz_path_list_free(list: *const BandageGbzPathList) {
    if !list.is_null() {
        unsafe {
            drop(Box::from_raw(list as *mut OwnedPathList));
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_extract_region(
    session: *mut BandageGbzSession,
    sample: *const c_char,
    haplotype: i64,
    contig: *const c_char,
    start_bp: u64,
    end_bp: u64,
    context_bp: u32,
    snarl_mode: u32,
    max_nodes: u64,
    err_out: *mut *mut c_char,
) -> *mut BandageGbzSubgraph {
    clear_err(err_out);
    if session.is_null() {
        set_err(err_out, "Null session passed to bgz_extract_region");
        return ptr::null_mut();
    }
    let Some(contig_str) = (unsafe { cstr_to_opt_str(contig) }) else {
        set_err(err_out, "Empty contig passed to bgz_extract_region");
        return ptr::null_mut();
    };
    if end_bp <= start_bp {
        set_err(err_out, &format!("Invalid genomic interval {}..{} (end must be > start)", start_bp, end_bp));
        return ptr::null_mut();
    }
    let sample_opt = unsafe { cstr_to_opt_str(sample) };
    let hap_opt = if haplotype >= 0 {
        Some(haplotype as usize)
    } else {
        None
    };
    let snarl_out = parse_snarl_mode(snarl_mode);
    let limit = if max_nodes > 0 { Some(max_nodes as usize) } else { None };

    let s = unsafe { &*session };
    match &s.backend {
        SessionBackend::InMemory(st) => {
            let gbz = &st.gbz;
            let fragments = match find_matching_inmemory_paths(gbz, sample_opt, hap_opt, contig_str) {
                Ok(f) => f,
                Err(e) => {
                    set_err(err_out, &e);
                    return ptr::null_mut();
                }
            };

            // Fast parity path: when the queried interval lies on a single indexed reference path
            // fragment, delegate directly to gbz-base's Subgraph::from_gbz (around_interval),
            // matching Subgraph::from_db on .gbz.db identically.
            {
                let mut pi_outer = st.path_index.lock().unwrap();
                if pi_outer.is_none() {
                    *pi_outer = Some(PathIndex::new(gbz, SAMPLE_INTERVAL_BP, false).ok());
                }
                if let Some(Some(pi)) = pi_outer.as_ref() {
                    let matching_frags: Vec<(usize, &FullPathName, u64)> = fragments
                        .iter()
                        .filter_map(|(pid, fname)| {
                            let idx_off = pi.path_to_offset(*pid)?;
                            let f_start = fname.fragment as u64;
                            let f_len = pi.path_length(idx_off)? as u64;
                            let f_end = f_start + f_len;
                            if f_end > start_bp && f_start < end_bp {
                                Some((*pid, fname, f_end))
                            } else {
                                None
                            }
                        })
                        .collect();
                    if matching_frags.len() == 1 {
                        let (_pid, fname, f_end) = matching_frags[0];
                        let eff_end = end_bp.min(f_end);
                        if eff_end > start_bp {
                            let mut chains_guard = st.chains.lock().unwrap();
                            if snarl_out != SnarlOutput::None && chains_guard.is_none() {
                                *chains_guard = Some(algorithms::find_chains(gbz));
                            }
                            let mut query = SubgraphQuery::path_interval(
                                fname,
                                (start_bp as usize)..(eff_end as usize),
                            )
                            .with_context(context_bp as usize)
                            .with_snarls(snarl_out)
                            .with_haplotypes(HaplotypeOutput::All);
                            if let Some(lim) = limit {
                                query = query.with_limit(Some(lim));
                            }
                            let mut sub = Subgraph::new();
                            if sub.from_gbz(gbz, Some(pi), chains_guard.as_ref(), &query).is_ok() {
                                if let Ok(owned) = subgraph_to_owned(&sub, Some(gbz)) {
                                    return Box::into_raw(Box::new(BandageGbzSubgraph { owned }));
                                }
                            }
                        }
                    }
                }
            }

            let mut seed_nodes: BTreeSet<usize> = BTreeSet::new();
            let mut active_seeds: Vec<(usize, FullPathName, Pos, usize)> = Vec::new();
            let mut max_frag_end = 0u64;
            for &(path_id, ref fname) in &fragments {
                if let Err(e) = ensure_sampled_path(st, path_id) {
                    set_err(err_out, &e);
                    return ptr::null_mut();
                }
                let guard = st.sampled_paths.lock().unwrap();
                let sp = guard.get(&path_id).unwrap();
                let frag_start = fname.fragment as u64;
                let frag_end = frag_start + sp.length_bp as u64;
                max_frag_end = max_frag_end.max(frag_end);
                if frag_end <= start_bp || frag_start >= end_bp {
                    continue;
                }
                let local_start = start_bp.saturating_sub(frag_start) as usize;
                let local_end = (end_bp.min(frag_end) - frag_start) as usize;
                if local_end <= local_start {
                    continue;
                }
                let cp_idx = sp.checkpoints.partition_point(|&(bp, _)| bp <= local_start);
                let (mut bp, mut pos) = if cp_idx > 0 {
                    sp.checkpoints[cp_idx - 1]
                } else if !sp.checkpoints.is_empty() {
                    sp.checkpoints[0]
                } else {
                    continue;
                };
                let index: &GBWT = gbz.as_ref().as_ref();
                let mut first_hit: Option<(Pos, usize)> = None;
                loop {
                    let node_id = support::node_id(pos.node);
                    let nlen = gbz.sequence_len(node_id).unwrap_or(0);
                    let node_end = bp + nlen;
                    if node_end > local_start && bp < local_end {
                        seed_nodes.insert(node_id);
                        if first_hit.is_none() {
                            first_hit = Some((pos, bp));
                        }
                    }
                    if node_end >= local_end {
                        break;
                    }
                    bp = node_end;
                    match index.forward(pos) {
                        Some(next) => pos = next,
                        None => break,
                    }
                }
                if let Some((fpos, fbp)) = first_hit {
                    active_seeds.push((path_id, fname.clone(), fpos, fbp));
                }
            }

            if seed_nodes.is_empty() {
                set_err(
                    err_out,
                    &format!(
                        "Region '{}:{}-{}' is outside path bounds (max end {} bp)",
                        contig_str, start_bp, end_bp, max_frag_end
                    ),
                );
                return ptr::null_mut();
            }

            let mut sub = Subgraph::new();
            sub.set_limit(limit);
            if let Err(e) = sub.around_nodes(GraphReference::Gbz(gbz), &seed_nodes, context_bp as usize) {
                set_err(err_out, &format!("GBZ subgraph extraction failed: {}", e));
                return ptr::null_mut();
            }

            if snarl_out != SnarlOutput::None {
                let mut chains_guard = st.chains.lock().unwrap();
                if chains_guard.is_none() {
                    *chains_guard = Some(algorithms::find_chains(gbz));
                }
                if let Err(e) = sub.extract_snarls(GraphReference::Gbz(gbz), snarl_out, chains_guard.as_ref()) {
                    set_err(err_out, &format!("GBZ snarl extraction failed: {}", e));
                    return ptr::null_mut();
                }
            }

            if let Err(e) = sub.extract_paths(None, HaplotypeOutput::All) {
                set_err(err_out, &format!("GBZ path extraction failed: {}", e));
                return ptr::null_mut();
            }

            let owned = match subgraph_to_owned(&sub, Some(gbz)) {
                Ok(o) => o,
                Err(e) => {
                    set_err(err_out, &e);
                    return ptr::null_mut();
                }
            };
            let margin = end_bp.saturating_add(context_bp as u64).saturating_add(16_384);
            let traced = trace_inmemory_query_walk_spans(st, &sub, &active_seeds, margin);
            let final_owned = apply_traced_query_walks(owned, traced);
            Box::into_raw(Box::new(BandageGbzSubgraph { owned: final_owned }))
        }
        SessionBackend::Sqlite(st) => {
            let (target, is_indexed) = match find_matching_sqlite_target(st, sample_opt, hap_opt, contig_str) {
                Ok(t) => t,
                Err(e) => {
                    set_err(err_out, &e);
                    return ptr::null_mut();
                }
            };
            let db_guard = st.db.lock().unwrap();
            if !is_indexed {
                set_err(
                    err_out,
                    &format!(
                        "Path '{}' is not indexed in this .gbz.db ReferenceIndex; rebuild with '--reference-sample {}' or query an indexed path.",
                        target, target.sample
                    ),
                );
                return ptr::null_mut();
            }
            let mut iface = match GraphInterface::new(&db_guard) {
                Ok(i) => i,
                Err(e) => {
                    set_err(err_out, &format!("Database query interface error: {}", e));
                    return ptr::null_mut();
                }
            };
            let mut query = SubgraphQuery::path_interval(&target, (start_bp as usize)..(end_bp as usize))
                .with_context(context_bp as usize)
                .with_snarls(snarl_out)
                .with_haplotypes(HaplotypeOutput::All);
            if let Some(lim) = limit {
                query = query.with_limit(Some(lim));
            }
            let mut sub = Subgraph::new();
            if let Err(e) = sub.from_db(&mut iface, &query) {
                set_err(err_out, &format!("GBZ-base region query failed: {}", e));
                return ptr::null_mut();
            }
            let owned = match subgraph_to_owned(&sub, None) {
                Ok(o) => o,
                Err(e) => {
                    set_err(err_out, &e);
                    return ptr::null_mut();
                }
            };
            Box::into_raw(Box::new(BandageGbzSubgraph { owned }))
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_extract_nodes(
    session: *mut BandageGbzSession,
    node_ids: *const u64,
    node_id_count: usize,
    context_bp: u32,
    snarl_mode: u32,
    max_nodes: u64,
    err_out: *mut *mut c_char,
) -> *mut BandageGbzSubgraph {
    clear_err(err_out);
    if session.is_null() {
        set_err(err_out, "Null session");
        return ptr::null_mut();
    }
    if node_ids.is_null() || node_id_count == 0 {
        set_err(err_out, "No seed node IDs provided");
        return ptr::null_mut();
    }
    let slice = unsafe { std::slice::from_raw_parts(node_ids, node_id_count) };
    let seeds: BTreeSet<usize> = slice.iter().map(|&v| v as usize).collect();
    let snarl_out = parse_snarl_mode(snarl_mode);
    let limit = if max_nodes > 0 { Some(max_nodes as usize) } else { None };
    let query = SubgraphQuery::nodes(seeds)
        .with_context(context_bp as usize)
        .with_snarls(snarl_out)
        .with_haplotypes(HaplotypeOutput::All)
        .with_limit(limit);

    let s = unsafe { &*session };
    match &s.backend {
        SessionBackend::InMemory(st) => {
            let mut chains_guard = st.chains.lock().unwrap();
            let chains_ref = if snarl_out != SnarlOutput::None {
                if chains_guard.is_none() {
                    *chains_guard = Some(algorithms::find_chains(&st.gbz));
                }
                chains_guard.as_ref()
            } else {
                None
            };
            let mut sub = Subgraph::new();
            if let Err(e) = sub.from_gbz(&st.gbz, None, chains_ref, &query) {
                set_err(err_out, &format!("GBZ node query failed: {}", e));
                return ptr::null_mut();
            }
            match subgraph_to_owned(&sub, Some(&st.gbz)) {
                Ok(owned) => Box::into_raw(Box::new(BandageGbzSubgraph { owned })),
                Err(e) => {
                    set_err(err_out, &e);
                    ptr::null_mut()
                }
            }
        }
        SessionBackend::Sqlite(st) => {
            let db_guard = st.db.lock().unwrap();
            let mut iface = match GraphInterface::new(&db_guard) {
                Ok(i) => i,
                Err(e) => {
                    set_err(err_out, &format!("Database query interface error: {}", e));
                    return ptr::null_mut();
                }
            };
            let mut sub = Subgraph::new();
            if let Err(e) = sub.from_db(&mut iface, &query) {
                set_err(err_out, &format!("GBZ-base node query failed: {}", e));
                return ptr::null_mut();
            }
            match subgraph_to_owned(&sub, None) {
                Ok(owned) => Box::into_raw(Box::new(BandageGbzSubgraph { owned })),
                Err(e) => {
                    set_err(err_out, &e);
                    ptr::null_mut()
                }
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_extract_entire(
    session: *mut BandageGbzSession,
    max_nodes: u64,
    err_out: *mut *mut c_char,
) -> *mut BandageGbzSubgraph {
    clear_err(err_out);
    if session.is_null() {
        set_err(err_out, "Null session");
        return ptr::null_mut();
    }
    let s = unsafe { &*session };
    let st = match &s.backend {
        SessionBackend::InMemory(st) => st,
        SessionBackend::Sqlite(_) => {
            set_err(err_out, "Cannot extract entire graph from a SQLite .gbz.db without specifying a --region");
            return ptr::null_mut();
        }
    };
    let gbz = &st.gbz;
    if max_nodes > 0 && (gbz.nodes() as u64) > max_nodes {
        set_err(
            err_out,
            &format!(
                "GBZ graph has {} nodes (exceeds full-load limit {}); specify a genomic window with --region",
                gbz.nodes(),
                max_nodes
            ),
        );
        return ptr::null_mut();
    }

    let mut owned_seqs = Vec::with_capacity(gbz.nodes());
    let mut owned_nodes = Vec::with_capacity(gbz.nodes());
    let mut owned_edges = Vec::new();

    for node_id in gbz.node_iter() {
        let seq_bytes = gbz.sequence(node_id).unwrap_or(b"");
        let seq_str = std::str::from_utf8(seq_bytes).unwrap_or("");
        let c_seq = to_cstring_lossy(seq_str);
        let seq_ptr = c_seq.as_ptr();
        let seq_len = c_seq.as_bytes().len();
        owned_seqs.push(c_seq);

        let hap_count = gbz
            .search_state(node_id, Orientation::Forward)
            .map(|x| x.len() as u64)
            .unwrap_or(1)
            .max(1);
        owned_nodes.push(BandageGbzNode {
            id: node_id as u64,
            seq: seq_ptr,
            seq_len,
            hap_count,
        });

        for from_o in [Orientation::Forward, Orientation::Reverse] {
            if let Some(succs) = gbz.successors(node_id, from_o) {
                for (to_id, to_o) in succs {
                    if support::edge_is_canonical((node_id, from_o), (to_id, to_o)) {
                        owned_edges.push(BandageGbzEdge {
                            from_id: node_id as u64,
                            from_rev: u8::from(from_o == Orientation::Reverse),
                            to_id: to_id as u64,
                            to_rev: u8::from(to_o == Orientation::Reverse),
                        });
                    }
                }
            }
        }
    }

    let mut owned_samples = Vec::new();
    let mut owned_contigs = Vec::new();
    let mut owned_walks = Vec::new();
    let mut owned_steps = Vec::new();

    if let Some(meta) = gbz.metadata() {
        for path_id in 0..gbz.paths() {
            let full = FullPathName::from_metadata(meta, path_id).unwrap_or_else(|| FullPathName {
                sample: "unknown".to_string(),
                contig: format!("path_{}", path_id),
                haplotype: 0,
                fragment: 0,
            });
            let mut bp_len = 0u64;
            let step_offset = owned_steps.len();
            if let Some(iter) = gbz.path(path_id, Orientation::Forward) {
                for (nid, orient) in iter {
                    bp_len += gbz.sequence_len(nid).unwrap_or(0) as u64;
                    owned_steps.push(BandageGbzWalkStep {
                        node_id: nid as u64,
                        is_rev: u8::from(orient == Orientation::Reverse),
                    });
                }
            }
            let step_count = owned_steps.len() - step_offset;
            let cs = to_cstring_lossy(&full.sample);
            let cc = to_cstring_lossy(&full.contig);
            let s_ptr = cs.as_ptr();
            let c_ptr = cc.as_ptr();
            owned_samples.push(cs);
            owned_contigs.push(cc);
            owned_walks.push(BandageGbzWalk {
                sample: s_ptr,
                contig: c_ptr,
                haplotype: clamp_u32(full.haplotype),
                seq_start: full.fragment as u64,
                seq_end: full.fragment as u64 + bp_len,
                has_coords: 1,
                is_query_path: 0,
                weight: 1,
                step_offset,
                step_count,
            });
        }
    }

    Box::into_raw(Box::new(BandageGbzSubgraph {
        owned: OwnedSubgraph {
            _seqs: owned_seqs,
            _samples: owned_samples,
            _contigs: owned_contigs,
            nodes: owned_nodes,
            edges: owned_edges,
            walks: owned_walks,
            walk_steps: owned_steps,
        },
    }))
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_node_count(sub: *const BandageGbzSubgraph) -> usize {
    if sub.is_null() { 0 } else { unsafe { &*sub }.owned.nodes.len() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_nodes(sub: *const BandageGbzSubgraph) -> *const BandageGbzNode {
    if sub.is_null() { ptr::null() } else { unsafe { &*sub }.owned.nodes.as_ptr() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_edge_count(sub: *const BandageGbzSubgraph) -> usize {
    if sub.is_null() { 0 } else { unsafe { &*sub }.owned.edges.len() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_edges(sub: *const BandageGbzSubgraph) -> *const BandageGbzEdge {
    if sub.is_null() { ptr::null() } else { unsafe { &*sub }.owned.edges.as_ptr() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_walk_count(sub: *const BandageGbzSubgraph) -> usize {
    if sub.is_null() { 0 } else { unsafe { &*sub }.owned.walks.len() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_walks(sub: *const BandageGbzSubgraph) -> *const BandageGbzWalk {
    if sub.is_null() { ptr::null() } else { unsafe { &*sub }.owned.walks.as_ptr() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_walk_step_count(sub: *const BandageGbzSubgraph) -> usize {
    if sub.is_null() { 0 } else { unsafe { &*sub }.owned.walk_steps.len() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_walk_steps(sub: *const BandageGbzSubgraph) -> *const BandageGbzWalkStep {
    if sub.is_null() { ptr::null() } else { unsafe { &*sub }.owned.walk_steps.as_ptr() }
}

#[no_mangle]
pub extern "C" fn bgz_subgraph_free(sub: *mut BandageGbzSubgraph) {
    if !sub.is_null() {
        unsafe {
            drop(Box::from_raw(sub));
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_create_db_from_file(
    gbz_path: *const c_char,
    out_db_path: *const c_char,
    ref_samples_space_sep: *const c_char,
    err_out: *mut *mut c_char,
) -> u8 {
    clear_err(err_out);
    let Some(in_str) = (unsafe { cstr_to_opt_str(gbz_path) }) else {
        set_err(err_out, "Empty input GBZ path");
        return 0;
    };
    let Some(out_str) = (unsafe { cstr_to_opt_str(out_db_path) }) else {
        set_err(err_out, "Empty output DB path");
        return 0;
    };
    let mut gbz: GBZ = match simple_sds::serialize::load_from(Path::new(in_str)) {
        Ok(g) => g,
        Err(e) => {
            set_err(err_out, &format!("Failed to load GBZ '{}': {}", in_str, e));
            return 0;
        }
    };

    if let Some(ref_str) = unsafe { cstr_to_opt_str(ref_samples_space_sep) } {
        let samples: Vec<String> = ref_str
            .split(|c: char| c.is_whitespace() || c == ',')
            .filter(|x| !x.is_empty())
            .map(|x| x.to_string())
            .collect();
        if !samples.is_empty() {
            let count = gbz.set_reference_samples(&samples);
            if count == 0 {
                set_err(err_out, &format!("None of requested reference samples ({}) exist in GBZ metadata", ref_str));
                return 0;
            }
        }
    } else if let Some(meta) = gbz.metadata() {
        // Ensure PGGB Haplotype-only GBZ files (no reference_samples tag and no generic paths) still populate ReferenceIndex.
        let existing_refs: BTreeSet<usize> = gbz.reference_sample_ids(true).into_iter().collect();
        let has_any_ref_path = meta.path_iter().any(|pn| existing_refs.contains(&pn.sample()));
        if !has_any_ref_path {
            let mut auto_samples: Vec<String> = meta
                .sample_iter()
                .filter_map(|bytes| std::str::from_utf8(bytes).ok())
                .filter(|s| *s != GENERIC_SAMPLE)
                .map(|s| s.to_string())
                .collect();
            auto_samples.sort();
            auto_samples.dedup();
            auto_samples.truncate(64);
            if !auto_samples.is_empty() {
                gbz.set_reference_samples(&auto_samples);
            }
        }
    }

    let chains = algorithms::find_chains(&gbz);
    if Path::new(out_str).exists() {
        if let Err(e) = fs::remove_file(out_str) {
            set_err(err_out, &format!("Failed to remove existing DB '{}': {}", out_str, e));
            return 0;
        }
    }

    match GBZBase::create(&gbz, &chains, Path::new(out_str)) {
        Ok(()) => 1,
        Err(e) => {
            set_err(err_out, &format!("Failed to build GBZ-base '{}': {}", out_str, e));
            0
        }
    }
}

#[no_mangle]
pub extern "C" fn bgz_write_synthetic_test_gbz(
    out_gbz_path: *const c_char,
    pggb_haplotype_only: u8,
    err_out: *mut *mut c_char,
) -> u8 {
    clear_err(err_out);
    let Some(out_str) = (unsafe { cstr_to_opt_str(out_gbz_path) }) else {
        set_err(err_out, "Empty output path");
        return 0;
    };

    let make_seq = |len: usize, seed: u8| -> String {
        const BASES: [u8; 4] = [b'A', b'C', b'G', b'T'];
        let mut s = String::with_capacity(len);
        for i in 0..len {
            let idx = (i + seed as usize * 3 + (i / 17)) % 4;
            s.push(BASES[idx] as char);
        }
        s
    };

    // Nodes 1..=11 spanning 200,000 bp across chr1 with 3 localized QTL bubbles (~20k, ~100k, ~180k).
    let node_specs: Vec<(usize, usize)> = vec![
        (1, 15_000),
        (2, 10_000),
        (3, 10_000),
        (4, 70_000),
        (5, 10_000),
        (6, 10_000),
        (7, 10_000),
        (8, 70_000),
        (9, 10_000),
        (10, 10_000),
        (11, 15_000),
    ];

    let node_seqs: Vec<String> = node_specs
        .iter()
        .map(|&(id, len)| make_seq(len, id as u8))
        .collect();

    let encode_path_nodes = |ids: &[usize]| -> Vec<usize> {
        ids.iter()
            .map(|&id| support::encode_node(id, Orientation::Forward))
            .collect()
    };

    let mut gbwt_builder = GBWTBuilder::new(true, true, 1024);
    let paths: Vec<(FullPathName, Vec<usize>)> = if pggb_haplotype_only != 0 {
        vec![
            (FullPathName::haplotype("LineA", "chr1", 0, 0), vec![1, 2, 4, 5, 8, 9, 11]),
            (FullPathName::haplotype("LineB", "chr1", 1, 0), vec![1, 3, 4, 6, 8, 9, 11]),
            (FullPathName::haplotype("LineC", "chr1", 1, 0), vec![1, 2, 4, 7, 8, 10, 11]),
            (FullPathName::haplotype("LineD", "chr1", 1, 0), vec![1, 3, 4, 6, 8, 10, 11]),
        ]
    } else {
        vec![
            (FullPathName::reference("GRCh38", "chr1"), vec![1, 2, 4, 5, 8, 9, 11]),
            (FullPathName::haplotype("HG002", "chr1", 1, 0), vec![1, 3, 4, 6, 8, 9, 11]),
            (FullPathName::haplotype("HG002", "chr1", 2, 0), vec![1, 2, 4, 7, 8, 10, 11]),
            (FullPathName::haplotype("HG005", "chr1", 1, 0), vec![1, 3, 4, 6, 8, 10, 11]),
        ]
    };

    for (name, ids) in paths {
        let enc = encode_path_nodes(&ids);
        if let Err(e) = gbwt_builder.insert(&enc, Some(name)) {
            set_err(err_out, &format!("GBWT insert failed: {}", e));
            return 0;
        }
    }
    let mut gbwt = match gbwt_builder.build() {
        Ok(g) => g,
        Err(e) => {
            set_err(err_out, &format!("GBWT build failed: {}", e));
            return 0;
        }
    };
    if pggb_haplotype_only == 0 {
        gbwt.tags_mut().insert(gbz::REFERENCE_SAMPLES_KEY, "GRCh38");
    }

    let mut raw_buf: Vec<u8> = Vec::new();
    let gbz_header = Header::<GBZPayload>::new();
    if let Err(e) = gbz_header.serialize(&mut raw_buf) {
        set_err(err_out, &e.to_string());
        return 0;
    }
    let tags = Tags::new();
    if let Err(e) = tags.serialize(&mut raw_buf) {
        set_err(err_out, &e.to_string());
        return 0;
    }
    let gbz_ver = GBZPayload::VERSION as usize;
    if let Err(e) = gbwt.serialize_version(&mut raw_buf, GBZPayload::gbwt_version(gbz_ver)) {
        set_err(err_out, &e.to_string());
        return 0;
    }
    let mut seq_header = Header::<SequencesPayload>::new();
    seq_header.payload_mut().nodes = node_specs.len();
    if let Err(e) = seq_header.serialize(&mut raw_buf) {
        set_err(err_out, &e.to_string());
        return 0;
    }
    let seq_arr = StringArray::from(node_seqs);
    if let Err(e) = seq_arr.compress(&mut raw_buf, None) {
        set_err(err_out, &e.to_string());
        return 0;
    }
    let empty_segs = StringArray::from(Vec::<String>::new());
    if let Err(e) = empty_segs.serialize(&mut raw_buf) {
        set_err(err_out, &e.to_string());
        return 0;
    }
    let empty_map = SparseVector::try_from_iter(std::iter::empty::<usize>()).unwrap();
    if let Err(e) = empty_map.serialize(&mut raw_buf) {
        set_err(err_out, &e.to_string());
        return 0;
    }

    let mut cursor = Cursor::new(&raw_buf);
    if let Err(e) = GBZ::load(&mut cursor) {
        set_err(err_out, &format!("Synthetic GBZ self-check failed: {}", e));
        return 0;
    }
    if let Err(e) = fs::write(out_str, &raw_buf) {
        set_err(err_out, &format!("Failed to write '{}': {}", out_str, e));
        return 0;
    }
    1
}
