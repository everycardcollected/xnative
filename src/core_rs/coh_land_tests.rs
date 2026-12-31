// Tests of `Coherence` that look at slot states: widening of upload ranges, a randomised model of guest, host and GPU
// around SharedLinear and PrivateTwin storages, and single tests of the same rules.
use crate::core::tex_jobs::{CohArea, CohWrote};
use super::coherence::*;
use super::coh_snap::{MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS};
use super::tex_jobs::{
    CohLayout, CohTexAll, CohTexLevel, CohTexPlane, CONV_WIDEN_BOTH, CONV_WIDEN_EXACT_BYTES, CONV_WIDEN_GAP_MAX,
    CONV_WIDEN_GAP_REFUSED, CONV_WIDEN_LEVEL, CONV_WIDEN_MERGES, CONV_WIDEN_WIDE_BYTES,
};

fn layout(va: u64, bytes: u64, width: u32) -> CohLayout {
    CohLayout {
        va, bytes, mode: 255, planes: 1, nmeta: 0, family: 1, plane0_e: 2, plane0_block: 1,
        plane_at: [0, 0], plane_bytes: [bytes, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width, height: (bytes / (u64::from(width) * 4)) as u32, depth: 1, levels: 1, slices: 1, format: 87,
    }
}
fn tex_all(bytes: u64, width: u32) -> CohTexAll {
    let mut p0 = CohTexPlane::default();
    p0.bytes = bytes; p0.slab = bytes; p0.e = 2; p0.block = 1; p0.levels = 1; p0.slabs = 1;
    let row = width * 4;
    p0.level[0] = CohTexLevel {
        base: 0, bytes, pitch: width, tx: 0, ty: 0, w: width, h: (bytes / u64::from(row)) as u32, d: 1, row,
        in_tail: 0, tail_bytes: 0,
    };
    CohTexAll { plane: [p0, CohTexPlane::default()], planes: 1, mode: 255, d3: 0, nmeta: 0, bytes, align: 256,
                meta_at: [0, 0], meta_bytes: [0, 0] }
}

const VA: u64 = 0x6_0000_0000;

/// A read-only 4-page storage: every part mapped and Both, except as `set` overrides (page index, part, state) or
/// unmaps (page index).
fn ro_storage(set: &[(usize, usize, PartState)], unmap: &[usize]) -> (Coherence, StorId) {
    let mut coh = Coherence::new();
    let bytes = 4 * MEM_PAGE;
    let pages: Vec<u32> = (0..4u32).map(|k| if unmap.contains(&(k as usize)) { MEM_NONE } else { 700 + k }).collect();
    let (_tid, sid, _) = coh.add(layout(VA, bytes, 512), Some(Box::new(tex_all(bytes, 512))), 960, 0, false, &pages).unwrap();
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Both, &[]);
    coh.unpin_stor(sid);
    let st = coh.stor_mut(sid).unwrap();
    if st.handle == 0 { st.handle = 960; }
    for sl in st.slots.iter_mut() { for p in 0..4 { if sl.page.is_some() { sl.state[p] = PartState::Both; } } }
    for &(si, p, s) in set { st.slots[si].state[p] = s; }
    (coh, sid)
}

#[test]
fn widen_across_both_only() {
    let pb = PART_BYTES;
    // Two changed parts (page 0 part 0, page 0 part 3) with Both between them: one merged range.
    let (mut coh, sid) = ro_storage(&[], &[]);
    let mut r = vec![(sid, 0, pb), (sid, 3 * pb, 4 * pb)];
    let (m, _) = coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH);
    assert_eq!((m, r.clone()), (1, vec![(sid, 0, 4 * pb)]), "Both gap merges");
    // Every other state in the gap keeps them apart.
    for s in [PartState::Gpu, PartState::Cpu, PartState::Stale, PartState::None, PartState::Meta] {
        let (mut coh, sid) = ro_storage(&[(0, 2, s)], &[]);
        let mut r = vec![(sid, 0, pb), (sid, 3 * pb, 4 * pb)];
        let (m, _) = coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH);
        assert_eq!((m, r.len()), (0, 2), "a {:?} part in the gap must never be widened over", s);
    }
    // An unmapped page in the gap keeps them apart.
    let (mut coh, sid) = ro_storage(&[], &[1]);
    let mut r = vec![(sid, 0, pb), (sid, 2 * MEM_PAGE, 2 * MEM_PAGE + pb)];
    let (m, _) = coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH);
    assert_eq!((m, r.len()), (0, 2), "unmapped gap");
    // A writable storage never widens.
    let (mut coh, sid) = ro_storage(&[], &[]);
    coh.stor_mut(sid).unwrap().writable = true;
    let mut r = vec![(sid, 0, pb), (sid, 3 * pb, 4 * pb)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH).0, 0, "writable twin");
    // A Both part with a pending merge / mark in flight is not idempotent: kept apart.
    let (mut coh, sid) = ro_storage(&[], &[]);
    coh.stor_mut(sid).unwrap().slots[0].busy = 1 << 1;
    let mut r = vec![(sid, 0, pb), (sid, 3 * pb, 4 * pb)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH).0, 0, "busy part");
    // Flags 0: untouched.
    let (mut coh, sid) = ro_storage(&[], &[]);
    let mut r = vec![(sid, 0, pb), (sid, 3 * pb, 4 * pb)];
    assert_eq!(coh.widen_upload_ranges(&mut r, 0), (0, 0));
    assert_eq!(r.len(), 2);
}

#[test]
fn whole_level_promotion() {
    let pb = PART_BYTES;
    let level = 4 * MEM_PAGE;
    // >= 50% of the level covered, the rest Both: the whole level (one job, whole=1).
    let (mut coh, sid) = ro_storage(&[], &[]);
    let mut r = vec![(sid, 0, level / 2 + pb)];
    let (_, p) = coh.widen_upload_ranges(&mut r, CONV_WIDEN_LEVEL);
    assert_eq!((p, r.clone()), (1, vec![(sid, 0, level)]));
    let jobs = coh.emit_jobs_batch(&r, false);
    assert!(!jobs.is_empty() && jobs.iter().all(|j| j.param[5] & 1 == 1), "whole-level fast path");
    // < 50%: no promotion.
    let (mut coh, sid) = ro_storage(&[], &[]);
    let mut r = vec![(sid, 0, level / 2 - pb)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_LEVEL).1, 0);
    // >= 50% but a Gpu part outside: no promotion.
    let (mut coh, sid) = ro_storage(&[(3, 3, PartState::Gpu)], &[]);
    let mut r = vec![(sid, 0, level / 2 + pb)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_LEVEL).1, 0);
    assert_eq!(r, vec![(sid, 0, level / 2 + pb)]);
    // The widened batch covers every byte of the exact one.
    let (mut coh, sid) = ro_storage(&[], &[]);
    let exact = coh.emit_jobs_batch(&[(sid, 0, pb), (sid, 3 * pb, 4 * pb)], false);
    let wide = coh.emit_jobs_batch_widen(&[(sid, 0, pb), (sid, 3 * pb, 4 * pb)], CONV_WIDEN_BOTH | CONV_WIDEN_LEVEL);
    let cover = |v: &[CohConvertJob]| v.iter().map(|j| (j.va, j.va + j.bytes)).collect::<Vec<_>>();
    for (lo, hi) in cover(&exact) {
        assert!(cover(&wide).iter().any(|&(a, b)| a <= lo && hi <= b), "widened jobs cover every exact job");
    }
    assert!(wide.len() <= exact.len());
    assert!(coh.conv_widen_stats()[0] >= 1);
}

/// A read-only `npages` x 64 KiB storage, every part mapped and Both (one level spanning all of it).
fn ro_storage_n(npages: u32) -> (Coherence, StorId) {
    let mut coh = Coherence::new();
    let bytes = u64::from(npages) * MEM_PAGE;
    let pages: Vec<u32> = (0..npages).map(|k| 900 + k).collect();
    let (_tid, sid, _) = coh.add(layout(VA, bytes, 512), Some(Box::new(tex_all(bytes, 512))), 961, 0, false, &pages).unwrap();
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Both, &[]);
    coh.unpin_stor(sid);
    let st = coh.stor_mut(sid).unwrap();
    if st.handle == 0 { st.handle = 961; }
    for sl in st.slots.iter_mut() { for p in 0..4 { sl.state[p] = PartState::Both; } }
    (coh, sid)
}

/// Bytes that widening without a gap limit would upload, for comparison.
fn legacy_widen_bytes(coh: &Coherence, ranges: &[(StorId, u64, u64)]) -> u64 {
    let mut v = ranges.to_vec();
    v.sort_unstable_by_key(|&(s, lo, hi)| (s.0, lo, hi));
    let mut w = 0usize;
    for i in 1..v.len() {
        let (sid, lo, hi) = v[i];
        let st = coh.stor(sid).unwrap();
        if v[w].0 == sid && lo >= v[w].2 && !st.writable && Coherence::bytes_all_both(st, v[w].2, lo) {
            v[w].2 = v[w].2.max(hi);
        } else {
            w += 1;
            v[w] = v[i];
        }
    }
    v.truncate(w + 1);
    v.iter().map(|&(_, lo, hi)| hi - lo).sum()
}

#[test]
fn widen_gap_cap() {
    let pb = PART_BYTES;
    // At the limit: merged.
    let (mut coh, sid) = ro_storage_n(32);
    let mut r = vec![(sid, 0, pb), (sid, pb + CONV_WIDEN_GAP_MAX, 2 * pb + CONV_WIDEN_GAP_MAX)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH).0, 1);
    assert_eq!(r, vec![(sid, 0, 2 * pb + CONV_WIDEN_GAP_MAX)]);
    let w = coh.conv_widen_stats();
    assert_eq!((w[CONV_WIDEN_EXACT_BYTES], w[CONV_WIDEN_WIDE_BYTES], w[CONV_WIDEN_GAP_REFUSED]), (2 * pb, 2 * pb + CONV_WIDEN_GAP_MAX, 0));
    // One part past the limit: kept apart, counted as refused, no byte more.
    let (mut coh, sid) = ro_storage_n(32);
    let mut r = vec![(sid, 0, pb), (sid, 2 * pb + CONV_WIDEN_GAP_MAX, 3 * pb + CONV_WIDEN_GAP_MAX)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH).0, 0);
    assert_eq!(r.len(), 2);
    let w = coh.conv_widen_stats();
    assert_eq!((w[CONV_WIDEN_MERGES], w[CONV_WIDEN_GAP_REFUSED], w[CONV_WIDEN_WIDE_BYTES]), (0, 1, 0));
    // Two dirty 16 KiB parts at both ends of a 2 MiB level of unchanged (Both) texels.
    let (mut coh, sid) = ro_storage_n(32);
    let end = 32 * MEM_PAGE;
    let exact = vec![(sid, 0, pb), (sid, end - pb, end)];
    let legacy = legacy_widen_bytes(&coh, &exact);
    assert_eq!(legacy, end, "negative control: the uncapped rule re-uploads the whole 2 MiB");
    let jobs = coh.emit_jobs_batch_widen(&exact, CONV_WIDEN_BOTH);
    let up: u64 = jobs.iter().map(|j| j.bytes).sum();
    assert_eq!(up, 2 * pb, "capped: exactly the two dirty parts");
    eprintln!("storm shape: legacy widening {} KiB -> capped {} KiB ({}x less)", legacy >> 10, up >> 10, legacy / up);
    // The jobs cover every exact job.
    let ex = coh.emit_jobs_batch(&exact, false);
    for j in &ex {
        assert!(jobs.iter().any(|k| k.va <= j.va && j.va + j.bytes <= k.va + k.bytes));
    }
    // Level promotion (at most 2x by its >= 50% rule) has no gap limit, and its extra bytes are counted.
    let (mut coh, sid) = ro_storage_n(4);
    let level = 4 * MEM_PAGE;
    let mut r = vec![(sid, 0, level / 2 + pb)];
    assert_eq!(coh.widen_upload_ranges(&mut r, CONV_WIDEN_LEVEL).1, 1);
    let w = coh.conv_widen_stats();
    assert_eq!((w[CONV_WIDEN_EXACT_BYTES], w[CONV_WIDEN_WIDE_BYTES]), (level / 2 + pb, level));
}

/// Random batches with small gaps: merged exactly when the gap is within the limit, never fewer bytes than the exact
/// ranges, and never more than without a limit.
#[test]
fn widen_cap_random() {
    let pb = PART_BYTES;
    let mut x = 0x9e37_79b9_7f4a_7c15u64;
    let mut rnd = |m: u64| { x ^= x << 13; x ^= x >> 7; x ^= x << 17; x % m };
    let (mut tot_exact, mut tot_legacy, mut tot_capped) = (0u64, 0u64, 0u64);
    for _ in 0..300 {
        let (mut coh, sid) = ro_storage_n(32);
        let nparts = 32 * 4;
        let mut parts: Vec<u64> = (0..1 + rnd(12)).map(|_| rnd(nparts)).collect();
        parts.sort_unstable();
        parts.dedup();
        let exact: Vec<(StorId, u64, u64)> = parts.iter().map(|&p| (sid, p * pb, (p + 1) * pb)).collect();
        let e: u64 = exact.iter().map(|&(_, lo, hi)| hi - lo).sum();
        let legacy = legacy_widen_bytes(&coh, &exact);
        let mut r = exact.clone();
        let _ = coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH);
        let c: u64 = r.iter().map(|&(_, lo, hi)| hi - lo).sum();
        assert!(e <= c && c <= legacy);
        for w in r.windows(2) { assert!(w[1].1 - w[0].2 > CONV_WIDEN_GAP_MAX, "every remaining gap is past the cap"); }
        tot_exact += e; tot_legacy += legacy; tot_capped += c;
    }
    eprintln!("random batches: exact {} KiB, legacy widen {} KiB, capped {} KiB", tot_exact >> 10, tot_legacy >> 10, tot_capped >> 10);
    assert!(tot_capped < tot_legacy);
}

#[test]
fn readd_telemetry() {
    let bytes = 4 * MEM_PAGE;
    let pages: Vec<u32> = (0..4u32).map(|k| 800 + k).collect();
    let mut coh = Coherence::new();
    let (tid, _sid, fresh) = coh.add(layout(VA, bytes, 512), Some(Box::new(tex_all(bytes, 512))), 970, 0, false, &pages).unwrap();
    assert!(fresh);
    assert_eq!(coh.conv_readd_stats(), [0, 0, 0], "a first add is not a re-add");
    let _ = coh.remove(tid, 1);
    // A different layout at the same VA is not a re-add.
    let (tid2, _, _) = coh.add(layout(VA, bytes, 256), Some(Box::new(tex_all(bytes, 256))), 971, 0, false, &pages).unwrap();
    assert_eq!(coh.conv_readd_stats(), [0, 0, 0]);
    let _ = coh.remove(tid2, 2);
    // The exact layout again: one read-only re-add of `bytes`, counted once.
    let (tid3, _, _) = coh.add(layout(VA, bytes, 512), Some(Box::new(tex_all(bytes, 512))), 972, 0, false, &pages).unwrap();
    assert_eq!(coh.conv_readd_stats(), [1, bytes, 1]);
    // A join of a live storage (same layout, not removed) is not a fresh storage: no count.
    let (_tid4, _, fresh4) = coh.add(layout(VA, bytes, 512), Some(Box::new(tex_all(bytes, 512))), 973, 0, true, &pages).unwrap();
    assert!(!fresh4);
    assert_eq!(coh.conv_readd_stats()[0], 1);
    let _ = tid3;
}

// A model of what surrounds SharedLinear and PrivateTwin storages, run against the real `Coherence`.
//
// Modelled: the C host (touch_impl and texSync of tex_store.c, tag-1 marks at submit, the drains at a ticket's end,
// `execProducerWait`, the copy at a SharedLinear -> private swap) and the GPU: three hardware queues that complete their own
// tickets in order and interleave at random; tickets queued before commit; target and static UAV writers marked at submit; dynamic
// image writers marked only at retire, through a dirty slot or, without a free slot, the global rows; failed tickets whose
// writes never land. Memory is one value id per 4 KiB cell of a physical page; every value knows its program order (`seq`) and its
// writer.
//
// Storages: A = 40 KiB SharedLinear at VA_A (cells 0..10 of its page; part 2 = A's last 8 KiB, 4 KiB of plain CPU data and N's first
// 4 KiB), N = 20 KiB PrivateTwin on the same page (cells 11..16), B = 64 KiB PrivateTwin on its own page. Per seed, A is written by
// the GPU only (a readback texture), or by the CPU too (an upload texture, which may flip). A's page can be remapped
// PA0 -> PA1 -> PA0, and A can be flipped at the host's request.
//
// Rules; the real code must break none, every planted fault at least one:
// I1   A CPU read that needed a SharedWait or readback sees every write of every succeeded ticket submitted before the fault that the
//      wait for producers covers (static writers, committed dynamic writers).
// I1k  Any read sees every write of a RETIRED succeeded ticket and every earlier CPU store to that cell.
// I2   No CPU store lands in A's SharedLinear bytes while a ticket that was submitted before the access and uses A's shared texture
//      is still running.
// I3   A read that misses a retired failed ticket's write to A happens only after the failure was reported (SL_FAILED).
// PTC  A read doesn't miss a retired GPU write whose tag-3 mark found its PrivateTwin part `Cpu`.
// PTR  A read doesn't miss a retired GPU write that a PrivateTwin's `Gpu` part held when its page was remapped.
// I4   The CPU's rights per (page, part) change ONLY by the marks the core returns and by fault grants (a read grant adds R, a write
//      grant RW). An access let through that `right_for` denies means that a mark is missing.
//
// Modes: `direct` = 1 (as in the game: A's `Gpu` parts keep MEM_R) or 0 (every read of a pending part waits).
//
// Planted faults (`SlNeg` bits; neg_sl = the bit in the core): 1 one scalar max ticket; 2 writers only at commit; 4 ignore dynamic
// writers; 8 keep SharedLinear across a remap (neg_sl 1); 16 grant beside A without a wait (neg_sl 4); 32 publish failed as ok;
// 64 drop dirty rows without a free slot; 128 no copy at the swap; 256 own-bytes store by hand (neg_sl 8); 512 a read skips the
// PrivateTwin's export (neg_sl 16); 1024 flip without waiting for readers (neg_sl 32); 2048 old readers of a flipped storage not
// waited for (neg_sl 64); 4096 a `Gpu` part grants R over PrivateTwin holders (neg_sl 128); 8192 a flip keeps MEM_R (neg_sl 256);
// 16384 a SharedLinear part grants W (neg_sl 512); 32768 a tag-3 mark on a `Cpu` part is dropped (neg_sl 1024); 65536 no export before
// a remap (neg_sl 2048); 131072 a pending CPU merge is uploaded only at the next fault (neg_sl 4096).
//
// The swap's copy runs after every ticket committed before the swap; the CPU never waits for it (`run_copy`).

const SL_CELLS: usize = 16;
const SL_CELL: u64 = 4096;
const SL_VA_A: u64 = 0x7_0000_0000;
const SL_VA_B: u64 = 0x7_0010_0000;
const PA0: u32 = 500;
const PA1: u32 = 501;
const SL_PART: u32 = 502;
const H_A: u32 = 901;
const H_N: u32 = 903;
const H_B: u32 = 902;
const SL_SLOTS: usize = 3;   // small pool, so that it often overflows

const NEG_SCALAR: u32 = 1;
const NEG_COMMIT_ONLY: u32 = 2;
const NEG_DYN: u32 = 4;
const NEG_ABA: u32 = 8;
const NEG_SIBLING: u32 = 16;
const NEG_FAILED: u32 = 32;
const NEG_OVERFLOW_DROP: u32 = 64;
const NEG_PRESERVE: u32 = 128;
const NEG_OWN_BYHAND: u32 = 256;
const NEG_RD_SKIP: u32 = 512;
const NEG_FLIP_EARLY: u32 = 1024;
const NEG_OLD_READERS: u32 = 2048;
const NEG_DR_SIBLING: u32 = 4096;
const NEG_DR_FLIP_KEEP: u32 = 8192;
const NEG_DR_WRITE: u32 = 16384;
const NEG_PT_CPU_MARK: u32 = 32768;
const NEG_PT_REMAP: u32 = 65536;
const NEG_PT_MERGE_LATE: u32 = 131072;
/// An own-bytes store into SharedLinear A that keeps it shared, granted without the wait for readers (neg_sl 8192).
const NEG_KEEP_NOWAIT: u32 = 262144;
/// `sl_wr_all_ok` survives `settle_slot` (neg_sl 32768).
const NEG_KEEP_WR_ALL_STALE: u32 = 524288;
/// No wait while `sl_gpu_use_gen == 0`, even with a GPU reader in flight (neg_sl 65536).
const NEG_KEEP_GEN0_NOWAIT: u32 = 1048576;
/// A store by hand beside a disjoint Gpu neighbour doesn't change the holders it overlaps (neg_sl 131072): CPU writes to
/// A are lost.
const NEG_WR_SKIP_NOAPPLY: u32 = 2097152;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum SlKind { Upload, Reader, Static, Dyn }

#[derive(Clone, Debug)]
struct SlTicket {
    id: u64, q: usize, kind: SlKind, stor: usize, cells: Vec<(usize, u32)>,
    shd: bool, texw: bool, committed: bool, done: bool, retired: bool, failed: bool,
    sl: bool, slot: Option<usize>, sl_failed_at: u64,
    sub_seq: u64, retired_seq: u64,
}

#[derive(Clone, Copy)]
struct SlVal { seq: u64, tk: u64 }

#[derive(Default, Debug, Clone)]
struct SlSt {
    violations: u64, i1: u64, i1k: u64, i2: u64, i3: u64,
    reads: u64, faulted_reads: u64, writes: u64, sl_waits: u64, readbacks: u64, flips: u64, remaps: u64,
    noslot: u64, failed: u64, tickets: u64, precommit_waits: u64, sl_publish_failed: u64,
    /// Violations of PTC and PTR, and how often their situations came up.
    ptc: u64, ptc_events: u64, ptr: u64, ptr_events: u64,
    /// Accesses let through that `right_for` denies.
    i4: u64,
    /// The PT_* counters at the end of each seed: CPU merges, marks without a snapshot, exports before a remap.
    pt_cpu_merged: u64, pt_cpu_nosnap: u64, pt_remap_exports: u64,
    /// SL_DONE_SETTLED (fault-gated settles), SL_FLIP_REVOKES (direct-read flips), reads with no fault.
    sl_settled: u64, sl_flip_revokes: u64, reads_nofault: u64,
    /// SL_CPU_WRITE_TO_PRIVATE, SL_NBR_PT_READ_SKIPPED, SL_NBR_WRITE_BYHAND, and the seeds whose A the CPU writes.
    cpu_flips: u64, nbr_pt_read_skipped: u64, nbr_write_byhand: u64, a_cpu_seeds: u64,
    /// SL_CPU_WRITE_KEPT, and the seeds that ended with A still SharedLinear although the CPU wrote its bytes.
    cpu_kept: u64, kept_sl_seeds: u64,
    /// SL_NBR_PT_WRITE_SKIPPED.
    nbr_pt_write_skipped: u64,
}

struct SlSim {
    coh: Coherence,
    neg: u32,
    rng: u64,
    seq: u64,
    mem: std::collections::HashMap<u32, [u32; SL_CELLS]>,
    vals: Vec<SlVal>,
    hist: std::collections::HashMap<(u32, usize), Vec<u32>>,   // (physical page, cell) -> values intended, program order
    twin: [[u32; SL_CELLS]; 3],                               // private twins of A (after flip), B, N
    tids: [u32; 3],
    sids: [StorId; 3],
    cells: [(usize, usize); 3],                                // [lo, hi) cells of A, B, N in their page
    a_page: u32,                                               // A's current physical page (VA_A's mapping)
    a_bind: u32,                                               // the page A's SharedLinear texture is bound to
    tks: Vec<SlTicket>,
    next_id: u64,
    slots: [bool; SL_SLOTS],
    ever_uav: [bool; 3],
    st: SlSt,
    trace: bool,
    pt_cpu_drop: std::collections::HashSet<u32>,
    pt_remap_drop: std::collections::HashSet<u32>,
    a_cpu: bool,   // the CPU stores into A's bytes this seed
    waited: Vec<usize>,
    /// The swap's copy that has not run yet. It runs after every ticket committed before the swap (this bound) and before
    /// anything that uses A's twin. The CPU never waits for it.
    copy_after: Option<u64>,
    /// mem's CPU rights per (physical page, part) (MEM_R | MEM_W; absent = MEM_RW): marks and fault grants only.
    prot: std::collections::HashMap<(u32, usize), u8>,
}

impl SlSim {
    fn rnd(&mut self, n: u64) -> u64 {
        self.rng ^= self.rng << 13; self.rng ^= self.rng >> 7; self.rng ^= self.rng << 17;
        self.rng % n.max(1)
    }
    fn page_of(&self, s: usize) -> u32 { if s == 1 { SL_PART } else { self.a_page } }
    fn va_page_of(&self, s: usize) -> u64 { if s == 1 { SL_VA_B } else { SL_VA_A } }
    fn is_sl(&self) -> bool { self.coh.is_shared_linear(self.tids[0]) }
    fn new_val(&mut self, tk: u64) -> u32 {
        self.seq += 1;
        self.vals.push(SlVal { seq: self.seq, tk });
        (self.vals.len() - 1) as u32
    }
    fn mem_mut(&mut self, pg: u32) -> &mut [u32; SL_CELLS] { self.mem.entry(pg).or_insert([0; SL_CELLS]) }
    fn mem_at(&self, pg: u32, c: usize) -> u32 { self.mem.get(&pg).map_or(0, |m| m[c]) }

    fn new(seed: u64, neg: u32, direct: bool, keep: u32) -> Self {
        let mut coh = Coherence::new();
        assert!(coh.set_sl_direct_read(direct));
        coh.set_sl_keep_on_write(keep);
        let bit = |m: u32, b: u32| if neg & m != 0 { b } else { 0 };
        coh.neg_sl = bit(NEG_ABA, 1) | bit(NEG_SIBLING, 4) | bit(NEG_OWN_BYHAND, 8) | bit(NEG_RD_SKIP, 16)
            | bit(NEG_FLIP_EARLY, 32) | bit(NEG_OLD_READERS, 64) | bit(NEG_DR_SIBLING, 128) | bit(NEG_DR_FLIP_KEEP, 256)
            | bit(NEG_DR_WRITE, 512) | bit(NEG_PT_CPU_MARK, 1024) | bit(NEG_PT_REMAP, 2048) | bit(NEG_PT_MERGE_LATE, 4096)
            | bit(NEG_KEEP_NOWAIT, 8192) | bit(NEG_KEEP_WR_ALL_STALE, 32768) | bit(NEG_KEEP_GEN0_NOWAIT, 65536)
            | bit(NEG_WR_SKIP_NOAPPLY, 131072);
        let mut tids = [0u32; 3];
        let mut sids = [StorId::INVALID; 3];
        let mut init_marks = Vec::new();   // tex_store.c current(): applied as the host does
        let specs = [(SL_VA_A, 40 * 1024u64, PA0, H_A, true), (SL_VA_B, 64 * 1024, SL_PART, H_B, false),
                     (SL_VA_A + 44 * 1024, 20 * 1024, PA0, H_N, false)];
        for (k, &(va, bytes, pg, h, sl)) in specs.iter().enumerate() {
            let (tid, sid, fresh) = coh.add_ex(layout(va, bytes, 256), Some(Box::new(tex_all(bytes, 256))), h, 0, true, &[pg], sl)
                .expect("add");
            assert!(fresh);
            match coh.current_begin(sid, false) {
                CurrentBeginResult::Ready { marks, .. } => init_marks.extend(marks),
                other => panic!("current_begin: {other:?}"),
            }
            let (mk, _) = coh.current_finish(sid, PartState::Cpu, &[]);
            init_marks.extend(mk);
            coh.unpin_stor(sid);
            tids[k] = tid;
            sids[k] = sid;
        }
        assert!(coh.is_shared_linear(tids[0]) && !coh.is_shared_linear(tids[1]) && !coh.is_shared_linear(tids[2]));
        let mut s = SlSim {
            coh, neg, rng: seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1, seq: 0,
            mem: std::collections::HashMap::new(), vals: vec![SlVal { seq: 0, tk: 0 }],
            hist: std::collections::HashMap::new(), twin: [[0; SL_CELLS]; 3], tids, sids,
            cells: [(0, 10), (0, 16), (11, 16)], a_page: PA0, a_bind: PA0, tks: Vec::new(), next_id: 1,
            slots: [false; SL_SLOTS], ever_uav: [false; 3], st: SlSt::default(),
            pt_cpu_drop: std::collections::HashSet::new(),
            pt_remap_drop: std::collections::HashSet::new(),
            a_cpu: false, waited: Vec::new(), copy_after: None, prot: std::collections::HashMap::new(),
            trace: std::env::var("SL_SIM_TRACE").ok().and_then(|v| v.parse::<u64>().ok()) == Some(seed),
        };
        s.apply_marks(&init_marks);
        // Some initial guest content.
        for pg in [PA0, PA1, SL_PART] {
            for c in 0..SL_CELLS {
                let v = s.new_val(0);
                s.mem_mut(pg)[c] = v;
                s.hist.entry((pg, c)).or_default().push(v);
            }
        }
        s.sync();
        // Faults on the CPU-write path need such an A in every seed to show.
        s.a_cpu = neg & (NEG_OWN_BYHAND | NEG_FLIP_EARLY | NEG_OLD_READERS | NEG_KEEP_NOWAIT | NEG_KEEP_WR_ALL_STALE | NEG_KEEP_GEN0_NOWAIT | NEG_WR_SKIP_NOAPPLY) != 0 || s.rnd(2) == 0;
        s
    }

    /// Is write `x` ordered after write `v` for the guest (so reading `v` once `x` must be visible is stale)? CPU program
    /// order; a GPU write submitted after a CPU store; a CPU store issued after the GPU writer retired (its fence); two
    /// GPU writes of one ticket or of one in-order queue, or with the first retired before the second was submitted.
    /// Anything else is a guest race (no fence between them): either value is a legal outcome.
    fn definitely_after(&self, v: u32, x: u32) -> bool {
        let (vi, xi) = (self.vals[v as usize], self.vals[x as usize]);
        if xi.seq <= vi.seq { return false; }
        match (vi.tk, xi.tk) {
            (0, _) => true,
            (t1, 0) => { let t = self.tk(t1); t.retired && t.retired_seq < xi.seq }
            (t1, t2) => {
                let (a, b) = (self.tk(t1), self.tk(t2));
                t1 == t2 || a.q == b.q || (a.retired && a.retired_seq < b.sub_seq)
            }
        }
    }

    fn stor_of_handle(&self, h: u32) -> Option<usize> { [H_A, H_B, H_N].iter().position(|&x| x == h) }

    /// tex_store.c apply_marks -> memMark: each mark sets its part's rights.
    fn apply_marks(&mut self, mk: &[CohMark]) {
        for m in mk { self.prot.insert((m.page, m.part as usize), m.right); }
    }
    fn prot_of(&self, pg: u32, part: usize) -> u8 { self.prot.get(&(pg, part)).copied().unwrap_or(MEM_RW) }
    /// mem.m grantMask after a fault the handler answered Done: a read grant adds R, a write grant RW.
    fn grant(&mut self, pg: u32, mask: u8, is_write: bool) {
        for p in 0..4usize {
            if mask & (1u8 << p) == 0 { continue; }
            let r = if is_write { MEM_RW } else { self.prot_of(pg, p) | MEM_R };
            self.prot.insert((pg, p), r);
        }
    }
    /// tex_store.c: takes MEM_R from a flipped storage's Gpu parts, before any swap.
    fn take_revokes(&mut self) {
        let mut mk = Vec::new();
        let _ = self.coh.sl_take_revokes(&mut mk);
        self.apply_marks(&mk);
    }

    /// texSync: settle Cpu parts; a PrivateTwin change uploads guest bytes (the job runs in-stream before later work).
    fn sync(&mut self) {
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let stamp = self.coh.sync_begin(&mut ch, &mut mk);
        self.apply_marks(&mk);
        // tex_store.c marks_of_changes: the marks landed, then merges are confirmed (a part reclaimed meanwhile re-settles).
        let mut from = 0usize;
        while from < ch.len() && ch[from..].iter().any(|c| c.merges != 0) {
            let end = ch.len();
            let mut mk2 = Vec::new();
            self.coh.confirm_marks(&mut ch, from, SettleWhen::Sync, stamp, &mut mk2);
            self.apply_marks(&mk2);
            from = end;
        }
        self.apply_changes(&ch);
        self.coh.handed_done();
    }
    /// The guest bytes of one 16 KiB part: each 4 KiB cell holds its value id in its first 4 bytes.
    fn part_bytes(&self, pg: u32, part: usize) -> Box<[u8; 16384]> {
        let mut b = Box::new([0u8; 16384]);
        for k in 0..4 { b[k * 4096..k * 4096 + 4].copy_from_slice(&self.mem_at(pg, part * 4 + k).to_le_bytes()); }
        b
    }
    fn apply_changes(&mut self, ch: &[CohChange]) {
        for c in ch {
            let Some(s) = self.stor_of_handle(c.handle) else { continue };
            if s == 0 { self.run_copy(); }
            let (lo, hi) = self.cells[s];
            for cell in lo..hi {
                if c.parts & (1u8 << (cell / 4)) != 0 { self.twin[s][cell] = self.mem_at(c.page, cell); }
            }
            // A merge part uploads only what the CPU changed since its snapshot (tex_store.c diff_merge_jobs).
            let st_off = if s == 2 { 11 } else { 0 };
            for p in 0..4usize {
                if c.merges & (1u8 << p) == 0 { continue; }
                let pb = self.part_bytes(c.page, p);
                for (rlo, rhi) in self.coh.diff_merge(c.stor_id, c.slot_idx, p, &pb, true) {
                    let (c0, c1) = (st_off + (rlo / SL_CELL) as usize, st_off + ((rhi + SL_CELL - 1) / SL_CELL) as usize);
                    for cell in c0..c1.min(hi) { self.twin[s][cell] = self.mem_at(c.page, cell); }
                }
            }
        }
    }

    /// The guest submits one ticket (queued, not yet committed by the executor).
    fn submit(&mut self) {
        self.sync();
        let id = self.next_id;
        self.next_id += 1;
        let r = self.rnd(100);
        let kind = if r < 15 { SlKind::Upload } else if r < 40 { SlKind::Reader } else if r < 70 { SlKind::Static } else { SlKind::Dyn };
        let stor = [0usize, 0, 0, 1, 2][self.rnd(5) as usize];
        let (lo, hi) = self.cells[stor];
        let mut cells = Vec::new();
        if matches!(kind, SlKind::Static | SlKind::Dyn) {
            let n = 1 + self.rnd(3) as usize;
            for _ in 0..n {
                let c = lo + self.rnd((hi - lo) as u64) as usize;
                let v = self.new_val(id);
                cells.push((c, v));
                let pg = self.page_of(stor);
                self.hist.entry((pg, c)).or_default().push(v);
            }
        }
        let shd = kind == SlKind::Reader || kind == SlKind::Dyn || (kind == SlKind::Static && self.rnd(4) != 0);
        let texw = kind == SlKind::Dyn || (kind == SlKind::Static && shd && self.rnd(2) == 0);
        let q = self.rnd(3) as usize;
        if kind == SlKind::Static {
            // gfx submit: a known (render-target / copy / static UAV) write is marked at put, stamped with its arrival.
            let mk = self.coh.gpu_wrote_ep(self.tids[stor], 1, id);
            self.apply_marks(&mk);
        }
        let sub_seq = self.seq;
        self.tks.push(SlTicket { id, q, kind, stor, cells, shd, texw, committed: false, done: false, retired: false,
                             failed: false, sl: false, slot: None, sl_failed_at: 0, sub_seq, retired_seq: 0 });
        self.st.tickets += 1;
    }
    fn tk(&self, id: u64) -> &SlTicket { &self.tks[(id - 1) as usize] }

    /// The executor commits the oldest queued ticket (encode: handles resolve to the texture current NOW).
    fn commit_one(&mut self) -> bool {
        let Some(i) = self.tks.iter().position(|t| !t.committed) else { return false };
        let sl_now = self.is_sl();
        let t = &mut self.tks[i];
        t.committed = true;
        t.sl = t.stor == 0 && t.kind != SlKind::Upload && sl_now;
        let (kind, stor, texw) = (t.kind, t.stor, t.texw);
        if kind == SlKind::Dyn || (kind == SlKind::Static && texw) {
            self.ever_uav[stor] |= true;
            // Only a ticket that may write an image takes a dirty slot; without a free one: noslot.
            if let Some(s) = self.slots.iter().position(|&b| !b) {
                self.slots[s] = true;
                self.tks[i].slot = Some(s);
            } else {
                self.st.noslot += 1;
            }
        }
        true
    }
    fn commit_through(&mut self, id: u64) {
        while self.tks.iter().any(|t| !t.committed && t.id <= id) { self.commit_one(); }
    }

    /// GPU: queue q completes its oldest committed, unfinished ticket.
    fn complete_head(&mut self, q: usize) -> bool {
        let Some(i) = self.tks.iter().position(|t| t.q == q && t.committed && !t.done) else { return false };
        if self.copy_after.is_some_and(|b| self.tks[i].id > b) {
            self.run_copy();
            return self.complete_head(q);
        }
        let failed = self.rnd(100) < 4;
        let (stor, sl, cells) = { let t = &self.tks[i]; (t.stor, t.sl, t.cells.clone()) };
        self.tks[i].done = true;
        self.tks[i].failed = failed;
        if failed {
            self.st.failed += 1;
            self.tks[i].sl_failed_at = self.coh.sl_stats()[SL_FAILED];
            return true;
        }
        for (c, v) in cells {
            if stor == 0 && sl { let b = self.a_bind; self.mem_mut(b)[c] = v; }   // straight into guest memory
            else { self.twin[stor][c] = v; }
        }
        true
    }
    /// A waited ticket: its queue completes everything up to it (in order).
    fn complete_through(&mut self, id: u64) {
        let q = self.tk(id).q;
        while !self.tk(id).done {
            assert!(self.complete_head(q), "ticket {id} not committed");
        }
    }

    /// gfxEnded(T) for the oldest unretired ticket, once it completed (exec retires in ticket order).
    fn retire_one(&mut self) -> bool {
        let Some(i) = self.tks.iter().position(|t| !t.retired) else { return false };
        if !self.tks[i].done { return false; }
        self.tks[i].retired = true;
        self.seq += 1;   // the clock ticks at a retire (the fence): ordering against later submits / stores is strict
        self.tks[i].retired_seq = self.seq;
        let t = self.tks[i].clone();
        let failed_seen = t.failed && self.neg & NEG_FAILED == 0;
        let rows = t.kind == SlKind::Dyn || (t.kind == SlKind::Static && t.texw);
        if self.trace { eprintln!("  retire {} kind {:?} stor {} slot {:?} failed {} rows {rows}", t.id, t.kind, t.stor, t.slot, t.failed); }
        if rows {
            let tid = self.tids[t.stor];
            if !self.coh.is_shared_linear(tid) && !t.failed {
                let mut hit = false;
                for &(c, v) in &t.cells {
                    let st = self.coh.test_slot_part(self.sids[t.stor], 0, c / 4).map(|x| x.0);
                    if st == Some(PartState::Cpu) { self.pt_cpu_drop.insert(v); hit = true; }
                }
                if hit { self.st.ptc_events += 1; }
            }
            match t.slot {
                Some(s) => {
                    self.slots[s] = false;
                    // pass 0, exact: a SharedLinear storage holds T's writes already (no mark), else tag 3 at T's stamp.
                    let mut mk = Vec::new();
                    if !(self.coh.is_shared_linear(tid) && self.coh.gpu_wrote_done_sl_ex(tid, t.id, failed_seen, &mut mk)) {
                        mk = self.coh.gpu_wrote_ep(tid, 3, t.id);
                    }
                    if self.trace { eprintln!("    marks {mk:?}"); }
                    self.apply_marks(&mk);
                }
                None => {
                    // pass 1, the global rows: stamped with the committed bound (not exact): a plain mark, SharedLinear
                    // or not.
                    if self.neg & NEG_OVERFLOW_DROP == 0 {
                        let stamp = self.tks.iter().filter(|x| x.committed).map(|x| x.id).max().unwrap_or(0);
                        let mk = self.coh.gpu_wrote_ep(tid, 3, stamp);
                        self.apply_marks(&mk);
                    }
                }
            }
        }
        if failed_seen { let _ = self.coh.sl_note_failed(t.id); }
        true
    }

    /// exec.c execProducerWait, as a model. Returns ok (no failed producer waited).
    fn producer_wait(&mut self, targets: &[usize], epoch: u64, flags: u32, readers: bool) -> bool {
        let unknown = readers || epoch == 0 || flags & (RB_SCOPE_UNKNOWN | RB_SCOPE_ALIAS) != 0;
        let e = if unknown { self.next_id - 1 } else { epoch };
        // Phase 1: every item put with arrival <= E is committed first.
        if self.neg & NEG_COMMIT_ONLY == 0 {
            if self.tks.iter().any(|t| !t.committed && t.id <= e) { self.st.precommit_waits += 1; }
            self.commit_through(e);
        }
        // Phase 2: committed, unretired tickets that may hold a producer (or, with readers, any reader).
        let uav = targets.iter().any(|&s| self.ever_uav[s]) && self.neg & NEG_DYN == 0;
        let mut want: Vec<u64> = self.tks.iter()
            .filter(|t| t.committed && !t.retired)
            .filter(|t| unknown || t.id <= e || (uav && t.shd && t.texw))
            .map(|t| t.id).collect();
        // last_used_ticket of each target: one scalar max over queues (as ExecObject.last_used_ticket).
        for &s in targets {
            if let Some(lu) = self.tks.iter().filter(|t| t.committed && !t.retired && t.stor == s && t.kind != SlKind::Upload).map(|t| t.id).max() {
                if !want.contains(&lu) { want.push(lu); }
            }
        }
        if self.neg & NEG_SCALAR != 0 && want.len() > 1 {
            let mx = *want.iter().max().unwrap();
            want = vec![mx];
        }
        let mut ok = true;
        for id in want {
            self.complete_through(id);
            if self.tk(id).failed && self.neg & NEG_FAILED == 0 { ok = false; }
        }
        ok
    }

    fn items_q(items: &[CohTouchItem]) -> Vec<(StorId, u32, usize, u64)> {
        items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect()
    }
    fn targets_of(&self, items: &[CohTouchItem]) -> Vec<usize> {
        let mut v: Vec<usize> = items.iter().filter_map(|it| self.sids.iter().position(|&s| s == it.stor_id)).collect();
        v.sort(); v.dedup(); v
    }

    /// One CPU access through tex_store.c's fault loop. Returns (faulted with a wait, by hand, ok); `self.waited`: the
    /// storages a SharedWait / readback of this access waited (the producer contract I1 holds for those).
    fn fault(&mut self, pg: u32, part: usize, fva: u64, is_write: bool, by_hand: bool) -> (bool, bool, bool) {
        let mut first = true;
        let mut waited = false;
        self.waited.clear();
        for _ in 0..64 {
            let pb = is_write.then(|| self.part_bytes(pg, part));
            let r = self.coh.touch_begin_page_ex(pg, part, is_write, first, by_hand, fva, 4, by_hand, true, false, pb.as_deref(), None);
            first = false;
            if self.trace { eprintln!("  fault pg {pg} part {part} w {is_write}: {r:?}"); }
            match r {
                TouchBeginResult::Done { grant_mask, .. } => {
                    self.grant(pg, grant_mask | (1u8 << part), is_write);
                    return (waited, false, true);
                }
                TouchBeginResult::ByHand => return (waited, true, true),
                TouchBeginResult::SharedWait { items, readers } => {
                    waited = true;
                    self.st.sl_waits += 1;
                    // tex_store.c: swap the flipped storages first (sl_process_detached), arm, then wait.
                    self.host_detached();
                    if readers {
                        let arm: Vec<(StorId, u32, usize)> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize)).collect();
                        self.coh.sl_wait_begin(&arm);
                    }
                    let ws: Vec<(StorId, u64)> = items.iter().map(|it| (it.stor_id, it.write_gen)).collect();
                    let (ep, fl, _) = self.coh.readback_scope(&ws);
                    let tg = self.targets_of(&items);
                    self.waited.extend_from_slice(&tg);
                    let ok = self.producer_wait(&tg, ep, fl, readers);
                    if !ok { self.st.sl_publish_failed += 1; }
                    let q = Self::items_q(&items);
                    let _ = self.coh.touch_shared_done(&q, readers, ok);
                }
                TouchBeginResult::WaitTurn => { self.host_detached(); }
                TouchBeginResult::Readback { items } => {
                    waited = true;
                    self.st.readbacks += 1;
                    let ws: Vec<(StorId, u64)> = items.iter().map(|it| (it.stor_id, it.write_gen)).collect();
                    let (ep, fl, _) = self.coh.readback_scope(&ws);
                    let tg = self.targets_of(&items);
                    self.waited.extend_from_slice(&tg);
                    let _ = self.producer_wait(&tg, ep, fl, false);
                    self.export_items(&items);
                    let q = Self::items_q(&items);
                    self.coh.touch_readback_done_parts(1, &q);
                }
                other => panic!("unexpected touch result {other:?}"),
            }
        }
        panic!("fault never resolved");
    }

    /// touch_readback_jobs: per item, first a pending CPU merge (what the CPU changed since the part's snapshot goes into
    /// the twin), then the twin's bytes of the part into guest memory.
    fn export_items(&mut self, items: &[CohTouchItem]) {
        for it in items {
            let Some(s) = self.sids.iter().position(|&x| x == it.stor_id) else { continue };
            if s == 0 { self.run_copy(); }
            let (lo, hi) = self.cells[s];
            let part = it.part as usize;
            if it.has_merge {
                let st_off = if s == 2 { 11 } else { 0 };
                let pb = self.part_bytes(it.page, part);
                for (rlo, rhi) in self.coh.diff_merge(it.stor_id, it.slot_idx, part, &pb, true) {
                    let (c0, c1) = (st_off + (rlo / SL_CELL) as usize, st_off + ((rhi + SL_CELL - 1) / SL_CELL) as usize);
                    for cell in c0..c1.min(hi) { self.twin[s][cell] = self.mem_at(it.page, cell); }
                }
            }
            for c in lo..hi {
                if c / 4 == part { let v = self.twin[s][c]; self.mem_mut(it.page)[c] = v; }
            }
        }
    }

    fn cpu_read(&mut self) {
        let s = self.rnd(4) as usize;   // 0 A, 1 B, 2 N, 3 plain bytes of A's page
        let (pg, c) = match s {
            3 => (self.a_page, 10),
            // Half of A's reads go to its last part (8, 9), shared with N's cell 11.
            0 if self.rnd(2) == 0 => (self.page_of(0), 8 + self.rnd(2) as usize),
            _ => { let (lo, hi) = self.cells[s]; (self.page_of(s), lo + self.rnd((hi - lo) as u64) as usize) }
        };
        let va_page = self.va_page_of(if s == 3 { 0 } else { s });
        let part = c / 4;
        let fault_seq = self.seq;
        let fault_id = self.next_id;   // tickets with id < fault_id were submitted before the access
        let committed_before: Vec<u64> = self.tks.iter().filter(|t| t.committed).map(|t| t.id).collect();
        let mut faulted = false;
        if self.trace { eprintln!("  read pg {pg} cell {c} right {} A {:?}", self.coh.right_for(pg, part), (0..4).map(|p| self.coh.test_slot_part(self.sids[0], 0, p).map(|x| x.0)).collect::<Vec<_>>()); }
        if self.prot_of(pg, part) & MEM_R == 0 {
            let by_hand = self.rnd(2) == 0;
            let (w, _, _) = self.fault(pg, part, va_page + c as u64 * SL_CELL + 16, false, by_hand);
            // I1 holds for the storages the fault waited for: a wait for a neighbour says nothing about the read
            // storage's dynamic writers. I1k holds for every read.
            faulted = w && (s == 3 || self.waited.contains(&s));
        } else {
            self.st.reads_nofault += 1;
            if self.coh.right_for(pg, part) & MEM_R == 0 {
                if self.trace { eprintln!("VIOLATION I4 read pg {pg} part {part}: mem grants R, the core denies it"); }
                self.st.i4 += 1; self.st.violations += 1;
            }
        }
        self.st.reads += 1;
        if faulted { self.st.faulted_reads += 1; }
        if s == 3 { return; }
        let v = self.mem_at(pg, c);
        let vseq = self.vals[v as usize].seq;
        let hist = self.hist.get(&(pg, c)).cloned().unwrap_or_default();
        let stor = s;
        let mut bad_k = false;
        let mut bad_1 = false;
        let mut bad_3 = false;
        let mut bad_ptc = false;
        let mut bad_ptr = false;
        for &w in &hist {
            let wi = self.vals[w as usize];
            if wi.seq > fault_seq || w == v { continue; }
            if wi.tk != 0 && self.tk(wi.tk).failed {
                // I3: a retired failed write the read misses must have been reported.
                let t = self.tk(wi.tk);
                if t.retired && stor == 0 && t.sl && wi.seq > vseq && self.coh.sl_stats()[SL_FAILED] == t.sl_failed_at { bad_3 = true; }
                continue;
            }
            if !self.definitely_after(v, w) { continue; }
            if wi.tk == 0 { bad_k = true; continue; }   // an earlier CPU store is not visible
            let t = self.tk(wi.tk);
            if t.retired && t.retired_seq <= fault_seq {
                // Reported under their own names.
                if self.pt_cpu_drop.contains(&w) { bad_ptc = true; }
                else if self.pt_remap_drop.contains(&w) { bad_ptr = true; }
                else { bad_k = true; }
                continue;
            }
            // I1: the producer contract of a faulted read: static writers submitted before; dynamic ones committed.
            if faulted && t.stor == stor && t.id < fault_id
                && (t.kind == SlKind::Static || (t.kind == SlKind::Dyn && committed_before.contains(&t.id)))
            {
                bad_1 = true;
            }
        }
        if self.trace && (bad_k || bad_1 || bad_3 || bad_ptc || bad_ptr) {
            let ws: Vec<String> = hist.iter().map(|&w| { let i = self.vals[w as usize]; format!("v{w}(seq {} tk {})", i.seq, i.tk) }).collect();
            eprintln!("VIOLATION read stor {stor} pg {pg} cell {c} faulted {faulted}: got v{v} seq {vseq}; hist {ws:?} k{bad_k} 1{bad_1} 3{bad_3} ptc{bad_ptc} ptr{bad_ptr}");
            for t in &self.tks { eprintln!("   {t:?}"); }
        }
        if bad_ptc { self.st.ptc += 1; self.st.violations += 1; }
        if bad_ptr { self.st.ptr += 1; self.st.violations += 1; }
        if bad_k { self.st.i1k += 1; self.st.violations += 1; }
        if bad_1 { self.st.i1 += 1; self.st.violations += 1; }
        if bad_3 { self.st.i3 += 1; self.st.violations += 1; }
    }

    fn cpu_write(&mut self) {
        let mut s = self.rnd(5) as usize;   // 0 A, 1 B, 2 N, 3/4 plain bytes of A's page (part 2: A's sibling)
        if s == 0 && !self.a_cpu { s = 3; }   // A is GPU-written only this seed
        let (pg, c) = match s {
            3 | 4 => (self.a_page, 10),
            _ => { let (lo, hi) = self.cells[s]; (self.page_of(s), lo + self.rnd((hi - lo) as u64) as usize) }
        };
        let va_page = self.va_page_of(if s >= 3 { 0 } else { s });
        let part = c / 4;
        let begin_id = self.next_id;
        if self.prot_of(pg, part) & MEM_W == 0 {
            let by_hand = self.rnd(3) == 0;
            let _ = self.fault(pg, part, va_page + c as u64 * SL_CELL + 16, true, by_hand);
        } else if self.coh.right_for(pg, part) & MEM_W == 0 {
            if self.trace { eprintln!("VIOLATION I4 store pg {pg} part {part}: mem grants W, the core denies it"); }
            self.st.i4 += 1; self.st.violations += 1;
        }
        // I2: the store lands; A's SharedLinear texture views these bytes.
        if pg == self.a_bind && c < 10 {
            let racing = self.tks.iter().any(|t| t.id < begin_id && !t.done && t.stor == 0 && t.sl && t.kind != SlKind::Upload);
            let sl_view = self.tks.iter().any(|t| t.stor == 0 && t.sl) || self.is_sl();
            if racing && sl_view {
                if self.trace { eprintln!("VIOLATION I2 store pg {pg} cell {c} begin {begin_id}"); }
                self.st.i2 += 1; self.st.violations += 1;
            }
        }
        let v = self.new_val(0);
        self.mem_mut(pg)[c] = v;
        self.hist.entry((pg, c)).or_default().push(v);
        self.st.writes += 1;
    }

    /// The host's SharedLinear -> private swap (exec_metal upgrade_tex_usage_ex to_private): a GPU-ordered copy after
    /// every committed ticket on every queue (flush_pending_tex_upgrades' global sync), then later work sees the twin.
    fn detach_swap(&mut self) {
        self.run_copy();
        self.copy_after = Some(self.tks.iter().filter(|t| t.committed).map(|t| t.id).max().unwrap_or(0));
    }
    /// Run the pending swap copy on the GPU timeline: every ticket committed before the swap completes first, then the
    /// copy reads A's guest bytes as they are NOW (CPU stores made since the swap included: those parts went Cpu and
    /// upload after it).
    fn run_copy(&mut self) {
        let Some(b) = self.copy_after.take() else { return };
        let ids: Vec<u64> = self.tks.iter().filter(|t| t.committed && !t.done && t.id <= b).map(|t| t.id).collect();
        for id in ids {
            // complete_through, without re-entering run_copy for later tickets of the queue (none precede id)
            let q = self.tk(id).q;
            while !self.tk(id).done { assert!(self.complete_head(q)); }
        }
        let (lo, hi) = self.cells[0];
        for c in lo..hi {
            self.twin[0][c] = if self.neg & NEG_PRESERVE != 0 { 0 } else { self.mem_at(self.a_bind, c) };
        }
    }

    /// tex_store.c sl_process_detached: swap every flipped storage before the fault's retry.
    fn host_detached(&mut self) {
        self.take_revokes();
        for (sid, h) in self.coh.sl_take_detached() {
            assert_eq!(h, H_A);
            self.detach_swap();
            self.coh.sl_detach_done(sid, true);
            self.st.flips += 1;
        }
    }

    fn host_flip(&mut self) {
        if !self.is_sl() { return; }
        let n = self.coh.sl_flip_handle(H_A);
        assert_eq!(n, 1);
        self.take_revokes();   // as texSlFlip of tex_store.c: rights are taken away before the swap
        let _ = self.coh.sl_take_detached();
        self.detach_swap();
        let _ = self.coh.sl_detach_done_handle(H_A, true);
        self.st.flips += 1;
    }

    /// The guest remaps A's VA page (PA0 <-> PA1) after waiting for every ticket using A or N (their fences).
    fn remap(&mut self) {
        let busy: Vec<u64> = self.tks.iter().filter(|t| !t.retired && (t.stor == 0 || t.stor == 2)).map(|t| t.id).collect();
        for id in busy {
            self.commit_through(id);
            self.complete_through(id);
        }
        while self.tks.iter().any(|t| (t.stor == 0 || t.stor == 2) && !t.retired) {
            if !self.retire_one() {
                let ids: Vec<u64> = self.tks.iter().filter(|t| !t.done).map(|t| t.id).collect();
                for id in ids { self.commit_through(id); self.complete_through(id); }
            }
        }
        let newpg = if self.a_page == PA0 { PA1 } else { PA0 };
        let oldpg = self.a_page;
        let mut hit = false;
        for k in [0usize, 2] {
            if self.coh.is_shared_linear(self.tids[k]) { continue; }
            let (lo, hi) = self.cells[k];
            for c in lo..hi {
                if self.coh.test_slot_part(self.sids[k], 0, c / 4).map(|x| x.0) != Some(PartState::Gpu) { continue; }
                for &w in self.hist.get(&(oldpg, c)).map(|v| v.as_slice()).unwrap_or(&[]) {
                    if self.vals[w as usize].tk != 0 && self.mem_at(oldpg, c) != w { self.pt_remap_drop.insert(w); hit = true; }
                }
            }
        }
        if hit { self.st.ptr_events += 1; }
        if self.trace { eprintln!("  REMAP {} -> {newpg} A {:?}", self.a_page, (0..4).map(|p| self.coh.test_slot_part(self.sids[0], 0, p).map(|x| x.0)).collect::<Vec<_>>()); }
        // The ticket before the page edit: the bytes of PrivateTwin Gpu parts go to the OLD page while the address still
        // maps it.
        let items = self.coh.remap_export_items(SL_VA_A, newpg);
        self.export_items(&items);
        let (mut ch, mut mk, mut dm) = (Vec::new(), Vec::new(), Vec::new());
        self.coh.mapped_apply_page_with_skip(SL_VA_A, newpg, false, |_| false, &mut ch, &mut mk, &mut dm);
        self.apply_marks(&mk);
        self.a_page = newpg;
        // texMapped -> sl_process_detached: swap first, then the jobs (they resolve the handle after the swap's copy).
        for (sid, _h) in self.coh.sl_take_detached() {
            self.detach_swap();
            self.coh.sl_detach_done(sid, true);
            self.st.flips += 1;
        }
        if self.trace { eprintln!("  REMAP done ch {ch:?} A {:?}", (0..4).map(|p| self.coh.test_slot_part(self.sids[0], 0, p).map(|x| x.0)).collect::<Vec<_>>()); }
        self.apply_changes(&ch);
        self.st.remaps += 1;
    }

    fn step(&mut self) {
        let ev = self.rnd(100);
        if self.trace {
            let part_states: Vec<String> = (0..3).map(|k| format!("{:?}", (0..4).map(|p| self.coh.test_slot_part(self.sids[k], 0, p).map(|x| x.0)).collect::<Vec<_>>())).collect();
            eprintln!("step ev {ev} a_page {} sl {} states {part_states:?} mem {:?} twins {:?}", self.a_page, self.is_sl(), self.mem.get(&self.a_page), self.twin);
        }
        if ev < 14 { self.submit(); }
        else if ev < 26 { let _ = self.commit_one(); }
        else if ev < 44 { let q = self.rnd(3) as usize; let _ = self.complete_head(q); }
        else if ev < 56 { let _ = self.retire_one(); }
        else if ev < 76 { self.cpu_read(); }
        else if ev < 95 { self.cpu_write(); }
        else if ev < 97 { self.sync(); }
        else if ev < 99 { if self.rnd(4) == 0 { self.host_flip(); } }
        else if self.rnd(3) == 0 { self.remap(); }
    }
}

fn sl_seed(seed: u64, neg: u32, steps: u32, direct: bool, keep: u32) -> SlSt {
    let mut s = SlSim::new(seed, neg, direct, keep);
    for _ in 0..steps { s.step(); }
    s.coh.assert_invariants();
    let sl = s.coh.sl_stats();
    s.st.cpu_flips = sl[SL_CPU_WRITE_TO_PRIVATE];
    s.st.nbr_pt_read_skipped = sl[SL_NBR_PT_READ_SKIPPED];
    s.st.nbr_pt_write_skipped = sl[SL_NBR_PT_WRITE_SKIPPED];
    s.st.nbr_write_byhand = sl[SL_NBR_WRITE_BYHAND];
    s.st.a_cpu_seeds = u64::from(s.a_cpu);
    s.st.cpu_kept = sl[SL_CPU_WRITE_KEPT];
    s.st.kept_sl_seeds = u64::from(s.st.cpu_kept > 0 && s.is_sl());
    s.st.sl_settled = sl[SL_DONE_SETTLED];
    s.st.sl_flip_revokes = sl[SL_FLIP_REVOKES];
    let pt = s.coh.pt_stats();
    s.st.pt_cpu_merged = pt[PT_CPU_MARK_MERGED];
    s.st.pt_cpu_nosnap = pt[PT_CPU_MARK_NOSNAP];
    s.st.pt_remap_exports = pt[PT_REMAP_EXPORTS];
    s.st
}

fn sl_run(seeds: u64, neg: u32, steps: u32, direct: bool, keep: u32) -> SlSt {
    let mut t = SlSt::default();
    let mut first_bad = 0u64;
    for k in 0..seeds {
        let s = sl_seed(k + 1, neg, steps, direct, keep);
        if s.violations > 0 && first_bad == 0 {
            first_bad = k + 1;
            eprintln!("first violating seed (neg {neg}, direct {direct}, keep {keep}): {first_bad} {s:?}");
        }
        t.violations += s.violations; t.i1 += s.i1; t.i1k += s.i1k; t.i2 += s.i2; t.i3 += s.i3;
        t.reads += s.reads; t.faulted_reads += s.faulted_reads; t.writes += s.writes; t.sl_waits += s.sl_waits;
        t.readbacks += s.readbacks; t.flips += s.flips; t.remaps += s.remaps; t.noslot += s.noslot;
        t.failed += s.failed; t.tickets += s.tickets; t.precommit_waits += s.precommit_waits;
        t.sl_publish_failed += s.sl_publish_failed;
        t.ptc += s.ptc; t.ptc_events += s.ptc_events; t.ptr += s.ptr; t.ptr_events += s.ptr_events; t.i4 += s.i4;
        t.pt_cpu_merged += s.pt_cpu_merged; t.pt_cpu_nosnap += s.pt_cpu_nosnap; t.pt_remap_exports += s.pt_remap_exports;
        t.sl_settled += s.sl_settled; t.sl_flip_revokes += s.sl_flip_revokes; t.reads_nofault += s.reads_nofault;
        t.cpu_flips += s.cpu_flips; t.nbr_pt_read_skipped += s.nbr_pt_read_skipped;
        t.nbr_pt_write_skipped += s.nbr_pt_write_skipped;
        t.nbr_write_byhand += s.nbr_write_byhand; t.a_cpu_seeds += s.a_cpu_seeds;
        t.cpu_kept += s.cpu_kept; t.kept_sl_seeds += s.kept_sl_seeds;
    }
    t
}

/// Direct reads on and off, 10,000 seeds x 400 steps each, no violation.
#[test]
fn multiqueue_oracle_10k() {
    // Both keep-on-write modes too: 0 (flip at the first own-bytes CPU write) and the default (keep
    // SharedLinear until the 8th episode of CPU writes).
    for (direct, keep) in [(true, SL_KEEP_ON_WRITE_DEFAULT), (false, SL_KEEP_ON_WRITE_DEFAULT), (true, 0), (false, 0)] {
        let t0 = std::time::Instant::now();
        let st = sl_run(10_000, 0, 400, direct, keep);
        eprintln!("[r86_63cd oracle] direct={direct} keep={keep} 10000 seeds x 400 steps in {:.2?}: {st:?}", t0.elapsed());
        assert_eq!(st.violations, 0, "real code (direct {direct}, keep {keep}): {st:?}");
        // The schedule really exercised what the oracle is about.
        assert!(st.readbacks > 1_000 && st.flips > 100 && st.remaps > 100, "{st:?}");
        assert!(st.noslot > 1_000 && st.failed > 1_000, "{st:?}");
        // CPU-written A flips, stores by hand beside it, and stores by hand beside a PrivateTwin.
        assert!(st.nbr_write_byhand > 1_000, "{st:?}");
        assert!(st.nbr_pt_write_skipped > 100, "Wave O3b write-side disjoint PT bypass must fire in oracle: {st:?}");
        assert!(st.cpu_flips <= st.a_cpu_seeds, "one CPU-write flip per seed at most: {st:?}");
        if keep == 0 {
            assert!(st.cpu_flips > 1_000 && st.cpu_kept == 0, "{st:?}");
        } else {
            // Own-bytes stores that kept A SharedLinear; flips by CPU writes only past the threshold (A is still flipped
            // by remaps and requests of the host in most seeds: `flips`).
            assert!(st.cpu_kept > 10_000 && st.kept_sl_seeds > 0 && st.cpu_flips < st.a_cpu_seeds / 2, "{st:?}");
        }
        // Both PrivateTwin situations came up.
        assert!(st.ptc_events > 100 && st.pt_cpu_merged > 100 && st.ptr_events > 10 && st.pt_remap_exports > 10, "{st:?}");
        if direct {
            assert!(st.sl_flip_revokes > 100 && st.reads_nofault > st.faulted_reads, "{st:?}");
        } else {
            // (nbr_pt_read_skipped counts only reads that WOULD have exported N: A Gpu at the fault.)
            assert!(st.sl_waits > 10_000 && st.precommit_waits > 1_000 && st.nbr_pt_read_skipped > 100, "{st:?}");
            assert!(st.sl_settled > 1_000, "{st:?}");
        }
    }
}

/// Every planted fault is caught in the modes it is about.
#[test]
fn oracle_negative_controls() {
    const OFF: &[bool] = &[false];
    const ON: &[bool] = &[true];
    const BOTH: &[bool] = &[true, false];
    // (fault, name, direct-read modes). The flip faults run with keep 0, the faults about keeping with the default.
    let muts: &[(u32, &str, &[bool])] = &[
        (NEG_SCALAR, "scalar max ticket", OFF), (NEG_COMMIT_ONLY, "writers only at commit", OFF),
        (NEG_DYN, "ignore dynamic image writers", OFF), (NEG_ABA, "stale mapping after remap (ABA)", BOTH),
        (NEG_SIBLING, "grant 16 KiB part ignoring the SL sibling", BOTH),
        (NEG_FAILED, "publish failed producer as ok", OFF),
        (NEG_OVERFLOW_DROP, "drop dirty rows on slot overflow", OFF),
        (NEG_PRESERVE, "skip SL -> private byte preservation", BOTH),
        (NEG_OWN_BYHAND, "own-bytes store by hand (bypasses the readers)", BOTH),
        (NEG_RD_SKIP, "read skips the PrivateTwin export of the part", OFF),
        (NEG_FLIP_EARLY, "own-bytes store flips without the readers wait", BOTH),
        (NEG_OLD_READERS, "flipped storage's old shared readers not waited", BOTH),
        (NEG_DR_SIBLING, "direct read: SL Gpu grants R over a PrivateTwin co-part holder", ON),
        (NEG_DR_FLIP_KEEP, "direct read: SL -> PrivateTwin flip keeps R on Gpu parts", ON),
        (NEG_DR_WRITE, "direct read: SL Gpu / Both part grants W", ON),
        (NEG_PT_CPU_MARK, "pre_pt_cpu_mark: tag-3 mark on a Cpu PrivateTwin part dropped", BOTH),
        (NEG_PT_REMAP, "pre_pt_remap: no PrivateTwin export before a remap", BOTH),
        (NEG_PT_MERGE_LATE, "pre_pt_cpu_mark: pending CPU merge uploaded at the fault, not the next sync", BOTH),
        (NEG_KEEP_NOWAIT, "keep-on-write: kept own-bytes store granted without the readers wait", BOTH),
        (NEG_KEEP_WR_ALL_STALE, "keep-on-write: sl_wr_all_ok left stale across settle_slot", BOTH),
        (NEG_KEEP_GEN0_NOWAIT, "keep-on-write: skip readers wait when sl_gpu_use_gen == 0", BOTH),
        (NEG_WR_SKIP_NOAPPLY, "Wave O3b: write-side bypass skips touch_apply_store_range on overlapping holder", BOTH),
    ];
    let mut caught = 0;
    let mut runs = 0;
    for &(neg, name, modes) in muts {
        for &direct in modes {
            // This one needs a flip at the host's request with readers in flight, then a store: rarer, more seeds.
            let seeds = if neg == NEG_OLD_READERS { 10_000 } else { 2_000 };
            let keep = if neg & (NEG_KEEP_NOWAIT | NEG_KEEP_WR_ALL_STALE | NEG_KEEP_GEN0_NOWAIT) != 0 {
                SL_KEEP_ON_WRITE_DEFAULT
            } else {
                0
            };
            let st = sl_run(seeds, neg, 400, direct, keep);
            eprintln!("[r86_63cd mutant {neg:6} direct={direct} keep={keep}] {name}: violations={} i1={} i1k={} i2={} i3={} i4={} ptc={} ptr={}",
                      st.violations, st.i1, st.i1k, st.i2, st.i3, st.i4, st.ptc, st.ptr);
            assert!(st.violations > 0, "mutant '{name}' ({neg}, direct {direct}, keep {keep}) was not detected: {st:?}");
            caught += 1;
            runs += 1;
        }
    }
    eprintln!("[r86_63cd mutants] {caught}/{runs} mutant runs caught ({} mutants)", muts.len());
}

/// One seed for debugging (not in the default run): SL_SIM_SEED, SL_SIM_NEG, SL_SIM_DIRECT (0/1), SL_SIM_STEPS; with SL_SIM_TRACE = the
/// seed.
#[test]
#[ignore]
fn oracle_one_seed() {
    let env = |k: &str, d: u64| std::env::var(k).ok().and_then(|v| v.parse::<u64>().ok()).unwrap_or(d);
    let st = sl_seed(env("SL_SIM_SEED", 1), env("SL_SIM_NEG", 0) as u32, env("SL_SIM_STEPS", 400) as u32, env("SL_SIM_DIRECT", 1) != 0,
                      env("SL_SIM_KEEP", u64::from(SL_KEEP_ON_WRITE_DEFAULT)) as u32);
    eprintln!("{st:?}");
}

/// Long run (not in the default run): 100,000 seeds x 1,000 steps with direct reads on and off.
#[test]
#[ignore]
fn multiqueue_oracle_soak() {
    for (direct, keep) in [(true, SL_KEEP_ON_WRITE_DEFAULT), (false, SL_KEEP_ON_WRITE_DEFAULT), (true, 0), (false, 0)] {
        let t0 = std::time::Instant::now();
        let st = sl_run(100_000, 0, 1_000, direct, keep);
        eprintln!("[r86_63cd soak] direct={direct} 100000 seeds x 1000 steps in {:.2?}: {st:?}", t0.elapsed());
        assert_eq!(st.violations, 0, "{st:?}");
    }
}

/// A fresh 40 KiB SharedLinear texture at SL_VA_A on PA0 (parts 0, 1 and the first half of 2), settled (all Both).
fn sl40() -> (Coherence, u32, StorId) { sl40_mode(false) }
/// `sl40` with direct reads = `direct`.
fn sl40_mode(direct: bool) -> (Coherence, u32, StorId) {
    let mut coh = Coherence::new();
    assert!(coh.set_sl_direct_read(direct));
    let (tid, sid, fresh) = coh.add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], true)
        .expect("add");
    assert!(fresh && coh.is_shared_linear(tid) && coh.stor_is_shared_linear(sid));
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Cpu, &[]);
    coh.unpin_stor(sid);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.is_empty(), "SharedLinear: no upload job ever ({ch:?})");
    (coh, tid, sid)
}
fn part_state(coh: &Coherence, sid: StorId, p: usize) -> PartState { coh.test_slot_part(sid, 0, p).unwrap().0 }

#[test]
fn shared_linear_zero_copy_read_write() {
    let (mut coh, tid, sid) = sl40();
    for p in 0..3 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    // CPU -> GPU: a store beside A's bytes in its last part that can't be done by hand waits for possible readers, the
    // part is granted (A's bytes in it go Cpu), and the submit's sync makes it Both again with NO upload job.
    let pb = Box::new([7u8; 16384]);
    let fva = SL_VA_A + 2 * PART_BYTES + 12 * 1024;
    match coh.touch_begin_page_ex(PA0, 2, true, true, false, fva, 4, false, true, false, Some(&pb), None) {
        TouchBeginResult::SharedWait { readers: true, .. } => {}   // a write to a Both part first waits possible readers
        other => panic!("{other:?}"),
    }
    // (the host waited the readers frontier)
    let wg = coh_wg(&coh, sid);
    let _ = coh.touch_shared_done(&[(sid, 0, 2, wg)], true, true);
    match coh.touch_begin_page_ex(PA0, 2, true, false, false, fva, 4, false, true, false, Some(&pb), None) {
        TouchBeginResult::Done { grant_mask, .. } => assert_eq!(grant_mask & 4, 4),
        other => panic!("{other:?}"),
    }
    assert!(coh.is_shared_linear(tid), "a store beside A's bytes never flips it");
    assert_eq!(part_state(&coh, sid, 2), PartState::Cpu);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.is_empty(), "0 import jobs: {ch:?}");
    assert_eq!(part_state(&coh, sid, 2), PartState::Both);
    assert!(coh.sl_stats()[SL_UPLOADS_SKIPPED] >= 1);
    assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0, "re-protected after the sync");

    // GPU -> CPU, unfinished writer: a tag-1 mark (put) makes the parts Gpu with NO job; the read fault is a SharedWait.
    let marks = coh.gpu_wrote_ep(tid, 1, 77);
    assert!(!marks.is_empty() && marks.iter().all(|m| m.right == 0), "the parts are protected (no job exists any more)");
    assert_eq!(part_state(&coh, sid, 1), PartState::Gpu);
    let (ep, fl, _) = coh.readback_scope(&[(sid, coh_wg(&coh, sid))]);
    assert_eq!((ep, fl & RB_SCOPE_UNKNOWN), (77, 0), "exact producer epoch for the frontier wait");
    let items = match coh.touch_begin_page_ex(PA0, 1, false, true, false, SL_VA_A + 16384, 4, false, true, false, None, None) {
        TouchBeginResult::SharedWait { items, readers: false } => items,
        other => panic!("expected SharedWait (never Readback), got {other:?}"),
    };
    let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
    assert_eq!(coh.touch_shared_done(&q, false, true), 1);
    assert_eq!(part_state(&coh, sid, 1), PartState::Both);
    assert!(coh.right_for(PA0, 1) & MEM_R != 0);
    assert!(coh.sl_stats()[SL_EXPORTS_SKIPPED] >= 1 && coh.sl_stats()[SL_WAIT_READ] >= 1);

    // GPU -> CPU, completed writer (exact own-slot tag 3 after the ticket ended): no protection at all, no wait.
    let (mut coh, tid, sid) = sl40();
    let s0 = coh.sl_stats();
    assert!(coh.gpu_wrote_done_sl(tid, 78));
    for p in 0..3 { assert_ne!(part_state(&coh, sid, p), PartState::Gpu, "a completed writer never protects"); }
    assert!(coh.right_for(PA0, 2) & MEM_R != 0, "readable immediately: 0 wait, 0 GPU work");
    assert_eq!(coh.sl_stats()[SL_DONE_MARKS], s0[SL_DONE_MARKS] + 1);
    coh.assert_invariants();
}
fn coh_wg(coh: &Coherence, sid: StorId) -> u64 {
    // The storage's current write generation, via a scope query that reports a moved generation.
    for g in 0..4096u64 { if coh.readback_scope(&[(sid, g)]).2 == 0 { return g; } }
    panic!("write_gen not found");
}

fn quads(items: &[CohTouchItem]) -> Vec<(StorId, u32, usize, u64)> {
    items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect()
}
/// tex_store.c's handling of a SharedWait: swap the flipped storages, arm, wait (nothing to do here), publish. Returns
/// the swapped storages.
fn host_shared_wait(coh: &mut Coherence, items: &[CohTouchItem], readers: bool) -> Vec<StorId> {
    let swapped: Vec<StorId> = coh.sl_take_detached().into_iter().map(|(sid, _)| sid).collect();
    for &sid in &swapped { coh.sl_detach_done(sid, true); }
    if readers {
        let arm: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize)).collect();
        coh.sl_wait_begin(&arm);
    }
    let _ = coh.touch_shared_done(&quads(items), readers, true);
    swapped
}
/// One CPU store through the fault loop until granted (Done) or by hand. Returns (result kind, SharedWaits, readers waits).
fn store_until(coh: &mut Coherence, part: usize, fva: u64, fbytes: u32, by_hand: bool) -> (&'static str, u32, u32) {
    let pb = Box::new([9u8; 16384]);
    let (mut waits, mut rwaits) = (0, 0);
    for k in 0..8 {
        match coh.touch_begin_page_ex(PA0, part, true, k == 0, by_hand, fva, fbytes, by_hand, true, false, Some(&pb), None) {
            TouchBeginResult::Done { .. } => return ("done", waits, rwaits),
            TouchBeginResult::ByHand => return ("byhand", waits, rwaits),
            TouchBeginResult::SharedWait { items, readers } => {
                waits += 1;
                rwaits += u32::from(readers);
                let _ = host_shared_wait(coh, &items, readers);
            }
            TouchBeginResult::WaitTurn => { let _ = host_shared_wait(coh, &[], false); }
            other => panic!("store: {other:?}"),
        }
    }
    panic!("store never resolved");
}
fn sync_now(coh: &mut Coherence) -> Vec<CohChange> {
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    ch
}

/// The first CPU store into a GPU-visible SharedLinear storage's own bytes waits for its readers ONCE and flips it to
/// PrivateTwin; the host swaps the texture before that wait. The next 100 stores, each after a sync, cost no GPU wait. A
/// Gpu part first waits for its writer, then flips. Planted fault neg_sl 32: the flip without the wait.
#[test]
fn shared_linear_own_cpu_write_flips_to_private() {
    for neg in [0u32, 32] {
        let (mut coh, tid, sid) = sl40();
        coh.set_sl_keep_on_write(0);   // flip at once
        coh.neg_sl = neg;
        let (kind, waits, rwaits) = store_until(&mut coh, 0, SL_VA_A + 64, 4, true);
        assert_eq!(kind, "done");
        assert!(!coh.is_shared_linear(tid) && !coh.stor_is_shared_linear(sid), "flipped to PrivateTwin");
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
        if neg == 0 {
            assert_eq!((waits, rwaits), (1, 1), "exactly one readers wait (swap first, then the wait)");
        } else {
            assert_eq!(rwaits, 0, "negative control: flipped with no readers wait");
            continue;
        }
        let ch = sync_now(&mut coh);
        assert!(ch.iter().any(|c| c.stor_id == sid && (c.parts | c.merges) & 1 != 0), "PrivateTwin upload: {ch:?}");
        let mut total_waits = 0;
        for k in 0..100u64 {
            let (kind, w, _) = store_until(&mut coh, (k % 2) as usize, SL_VA_A + (k % 2) * PART_BYTES + 128 + 8 * k, 4, true);
            assert_eq!(kind, "done");
            total_waits += w;
            let _ = sync_now(&mut coh);
        }
        assert_eq!(total_waits, 0, "stores #2..#101: 0 GPU waits");
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
        coh.assert_invariants();
    }
    // A pending GPU writer: the store waits it (no flip yet, the part is published Both), then flips at the retry.
    let (mut coh, tid, _sid) = sl40();
    coh.set_sl_keep_on_write(0);
    let _ = coh.gpu_wrote_ep(tid, 1, 9);
    let (kind, waits, rwaits) = store_until(&mut coh, 1, SL_VA_A + PART_BYTES + 32, 4, true);
    assert_eq!((kind, waits, rwaits), ("done", 2, 1));
    assert!(!coh.is_shared_linear(tid));
    // A store that doesn't touch A's bytes never flips it, nor does one into a Cpu part: a new storage stays Cpu until
    // its first sync.
    let mut coh = Coherence::new();
    let (tid, _sid, _) = coh.add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], true)
        .expect("add");
    assert!(coh.right_for(PA0, 0) & MEM_W != 0 || coh.is_shared_linear(tid));
    assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0);
}

/// A CPU store beside a SharedLinear storage's bytes in its 16 KiB part stays by hand, without a limit: 200 guest stores
/// and a 4 KiB host write, no grant, no wait, no flip. A store into A's OWN bytes there must wait for the readers and
/// flip; planted fault neg_sl 8: by hand.
#[test]
fn shared_linear_disjoint_neighbor_write_byhand_nowait() {
    let (mut coh, tid, sid) = sl40();
    let beside = SL_VA_A + 2 * PART_BYTES + 12 * 1024;   // part 2, past A's last byte (A ends at +8 KiB in part 2)
    for k in 0..200u64 {
        let (kind, waits, _) = store_until(&mut coh, 2, beside + 8 * (k % 64), 8, true);
        assert_eq!((kind, waits), ("byhand", 0), "store #{k}");
    }
    // A host write (MEM_SRC_HOST: a one-use grant, no PTE change) of a 4 KiB block.
    let (kind, waits, _) = store_until(&mut coh, 2, SL_VA_A + 2 * PART_BYTES + 12 * 1024, 4096, true);
    assert_eq!((kind, waits), ("byhand", 0));
    assert!(coh.is_shared_linear(tid));
    assert_eq!(part_state(&coh, sid, 2), PartState::Both, "the part stays protected");
    assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0);
    assert_eq!(coh.sl_stats()[SL_NBR_WRITE_BYHAND], 201);
    assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], 0);
    // Stores beside a SharedLinear Both part never fall out of ByHand.
    for k in 201..400u32 {
        let (kind, waits, rwaits) = store_until(&mut coh, 2, beside + 4 * u64::from(k % 64), 4, true);
        assert_eq!((kind, waits, rwaits), ("byhand", 0, 0), "disjoint neighbor store #{k} must stay ByHand");
    }
    assert_eq!(coh.test_slot_part(sid, 0, 2), Some((PartState::Both, 0)), "sl_part never increments by_hand_hits");
    assert_eq!(coh.sl_stats()[SL_NBR_WRITE_BYHAND], 400);
    assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], 0, "0 SharedWait GPU drains on >300 disjoint neighbor stores");
    assert!(coh.is_shared_linear(tid), "a neighbour store never flips");
    // A store into A's own bytes in part 2.
    for neg in [0u32, 8] {
        let (mut coh, tid, _sid) = sl40();
        coh.set_sl_keep_on_write(0);   // flip at once
        coh.neg_sl = neg;
        let own = SL_VA_A + 2 * PART_BYTES + 4 * 1024;
        let pb = Box::new([0u8; 16384]);
        let r = coh.touch_begin_page_ex(PA0, 2, true, true, true, own, 4, true, true, false, Some(&pb), None);
        match (neg, r) {
            (0, TouchBeginResult::SharedWait { readers: true, .. }) => assert!(!coh.is_shared_linear(tid)),
            (8, TouchBeginResult::ByHand) => {}   // the planted fault: under the readers
            (n, other) => panic!("neg {n}: {other:?}"),
        }
    }
}

/// A = SharedLinear sl40 (parts 0..2, its last 8 KiB in part 2) + N = 20 KiB PrivateTwin at +44 KiB (cells 11..16: its
/// first 4 KiB in part 2), both on PA0, settled.
fn sl40_with_pt_neighbor() -> (Coherence, u32, StorId, u32, StorId) { sl40_with_pt_neighbor_mode(false) }
fn sl40_with_pt_neighbor_mode(direct: bool) -> (Coherence, u32, StorId, u32, StorId) {
    let (mut coh, tid, sid) = sl40_mode(direct);
    let (ntid, nsid, fresh) = coh.add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))),
                                         H_N, 0, true, &[PA0], false).expect("add N");
    assert!(fresh);
    let _ = coh.current_begin(nsid, false);
    let _ = coh.current_finish(nsid, PartState::Cpu, &[]);
    coh.unpin_stor(nsid);
    let _ = sync_now(&mut coh);
    assert_eq!(part_state(&coh, nsid, 2), PartState::Both);
    (coh, tid, sid, ntid, nsid)
}
/// One CPU read through the fault loop. Returns (result kind, SharedWaits, exported storages).
fn read_until(coh: &mut Coherence, fva: u64, fbytes: u32, by_hand: bool) -> (&'static str, u32, Vec<StorId>) {
    let (mut waits, mut exported) = (0, Vec::new());
    for k in 0..8 {
        match coh.touch_begin_page_ex(PA0, 2, false, k == 0, by_hand, fva, fbytes, by_hand, true, false, None, None) {
            TouchBeginResult::Done { .. } => return ("done", waits, exported),
            TouchBeginResult::ByHand => return ("byhand", waits, exported),
            TouchBeginResult::SharedWait { items, readers } => { waits += 1; let _ = host_shared_wait(coh, &items, readers); }
            TouchBeginResult::Readback { items } => {
                for it in &items { if !exported.contains(&it.stor_id) { exported.push(it.stor_id); } }
                coh.touch_readback_done_parts(1, &quads(&items));
            }
            other => panic!("read: {other:?}"),
        }
    }
    panic!("read never resolved");
}

/// A CPU read of SharedLinear bytes beside a Gpu PrivateTwin waits only for the SharedLinear producer and finishes by
/// hand; the neighbour is not exported and stays Gpu and protected. A read of the neighbour's own bytes, or of an unknown
/// range, still exports it; planted fault neg_sl 16 skips that.
#[test]
fn shared_linear_read_with_untouched_private_neighbor_skips_export() {
    let (mut coh, tid, sid, ntid, nsid) = sl40_with_pt_neighbor();
    let _ = coh.gpu_wrote_ep(tid, 1, 10);    // A: a pending GPU writer (a readback texture)
    let _ = coh.gpu_wrote_ep(ntid, 1, 11);   // N: GPU-written, never read by the CPU
    assert_eq!((part_state(&coh, sid, 2), part_state(&coh, nsid, 2)), (PartState::Gpu, PartState::Gpu));
    let (kind, waits, exported) = read_until(&mut coh, SL_VA_A + 2 * PART_BYTES + 100, 8, true);
    assert_eq!((kind, waits), ("byhand", 1), "one SharedWait for A, then by hand");
    assert!(exported.is_empty(), "0 PrivateTwin export jobs: {exported:?}");
    assert_eq!(part_state(&coh, nsid, 2), PartState::Gpu, "N stays Gpu, unexported");
    assert_eq!(part_state(&coh, sid, 2), PartState::Both, "A published by its producer wait");
    assert_eq!(coh.right_for(PA0, 2) & MEM_R, 0, "the part stays protected (N's stale bytes)");
    assert_eq!(coh.sl_stats()[SL_NBR_PT_READ_SKIPPED], 1);
    assert_eq!(coh.sl_stats()[SL_EXPORTS_SKIPPED], 1);
    // Further reads of A's bytes there: by hand at once, still nothing exported.
    let (kind, waits, exported) = read_until(&mut coh, SL_VA_A + 2 * PART_BYTES + 200, 8, true);
    assert_eq!((kind, waits, exported.len()), ("byhand", 0, 0));
    // A read of N's own bytes exports N.
    for neg in [0u32, 16] {
        let (mut coh, tid, _sid, ntid, nsid) = sl40_with_pt_neighbor();
        coh.neg_sl = neg;
        let _ = coh.gpu_wrote_ep(tid, 1, 10);
        let _ = coh.gpu_wrote_ep(ntid, 1, 11);
        let (kind, _, exported) = read_until(&mut coh, SL_VA_A + 44 * 1024 + 8, 8, true);
        if neg == 0 {
            assert_eq!(kind, "done");
            assert_eq!(exported, vec![nsid], "a read of N's bytes exports N");
        } else {
            assert_eq!((kind, exported.len()), ("byhand", 0), "the mutant skips the export it needs");
        }
    }
    // An unknown range (fbytes 0) never skips: N is exported.
    let (mut coh, tid, _sid, ntid, nsid) = sl40_with_pt_neighbor();
    let _ = coh.gpu_wrote_ep(tid, 1, 10);
    let _ = coh.gpu_wrote_ep(ntid, 1, 11);
    let (_, _, exported) = read_until(&mut coh, SL_VA_A + 2 * PART_BYTES + 100, 0, true);
    assert_eq!(exported, vec![nsid]);
    // Not by hand (allow_by_hand 0): N exported.
    let (mut coh, tid, _sid, ntid, nsid) = sl40_with_pt_neighbor();
    let _ = coh.gpu_wrote_ep(tid, 1, 10);
    let _ = coh.gpu_wrote_ep(ntid, 1, 11);
    let (_, _, exported) = read_until(&mut coh, SL_VA_A + 2 * PART_BYTES + 100, 8, false);
    assert_eq!(exported, vec![nsid]);
    coh.assert_invariants();
}

/// After a flip at the host's request, tickets committed before the swap may still read the OLD shared texture: the first
/// CPU store into its Both bytes, and a write grant of a part with them, wait for those readers once, by a wait that
/// began after the swap. Planted fault neg_sl 64: granted at once.
#[test]
fn shared_linear_host_flip_waits_old_readers() {
    for neg in [0u32, 64] {
        let (mut coh, tid, sid) = sl40();
        coh.neg_sl = neg;
        assert_eq!(coh.sl_flip_handle(H_A), 1);
        let _ = coh.sl_take_detached();
        // A wait that began BEFORE the swap retires nothing.
        let pb = Box::new([1u8; 16384]);
        if neg == 0 {
            let items = match coh.touch_begin_page_ex(PA0, 0, true, true, true, SL_VA_A + 8, 4, true, true, false, Some(&pb), None) {
                TouchBeginResult::SharedWait { items, readers: true } => items,
                other => panic!("{other:?}"),
            };
            let arm: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize)).collect();
            coh.sl_wait_begin(&arm);          // still detach-pending: not armed
            coh.sl_detach_done(sid, true);    // the swap lands during the wait
            let _ = coh.touch_shared_done(&quads(&items), true, true);
        } else {
            coh.sl_detach_done(sid, true);
        }
        let (kind, waits, rwaits) = store_until(&mut coh, 0, SL_VA_A + 8, 4, true);
        assert_eq!(kind, "done");
        assert!(!coh.is_shared_linear(tid));
        if neg == 0 {
            assert_eq!((waits, rwaits), (1, 1), "the retry waits again (armed now), then grants");
            let _ = sync_now(&mut coh);
            let (_, waits, _) = store_until(&mut coh, 1, SL_VA_A + PART_BYTES + 8, 4, true);
            assert_eq!(waits, 0, "old readers retired: no further wait");
        } else {
            assert_eq!(waits, 0, "negative control: granted under the old readers");
        }
    }
}

/// Writes that wait for their producer: a newer writer marked during the wait keeps the part Gpu, and the retry waits for
/// it too. Planted fault neg_sl 2 (ignore the generation) publishes it early.
#[test]
fn shared_linear_wait_sees_newer_writer() {
    for neg in [0u32, 2] {
        let (mut coh, tid, sid) = sl40();
        coh.neg_sl = neg;
        let _ = coh.gpu_wrote_ep(tid, 1, 10);
        let items = match coh.touch_begin_page_ex(PA0, 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
            TouchBeginResult::SharedWait { items, .. } => items,
            other => panic!("{other:?}"),
        };
        let _ = coh.gpu_wrote_ep(tid, 1, 11);   // another thread's submit while the host waits epoch 10
        let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
        let n = coh.touch_shared_done(&q, false, true);
        if neg == 0 {
            assert_eq!(n, 0);
            assert_eq!(part_state(&coh, sid, 0), PartState::Gpu, "the retry must wait epoch 11 too");
            assert!(coh.sl_stats()[SL_WG_RETRY] >= 1);
        } else {
            assert_eq!(part_state(&coh, sid, 0), PartState::Both, "negative control: published early");
        }
    }
}

/// A store BESIDE the texture's bytes in a shared 16 KiB part waits for the texture's readers before the part is granted,
/// because the grant is the whole part. Planted fault neg_sl 4 grants it without a wait.
#[test]
fn shared_linear_sibling_part_store_waits_readers() {
    for neg in [0u32, 4] {
        let (mut coh, _tid, _sid) = sl40();
        coh.neg_sl = neg;
        let fva = SL_VA_A + 2 * PART_BYTES + 12 * 1024;   // part 2, past A's last byte (A ends at +8 KiB in part 2)
        let pb = Box::new([0u8; 16384]);
        let r = coh.touch_begin_page_ex(PA0, 2, true, true, false, fva, 4, false, true, false, Some(&pb), None);
        match (neg, r) {
            (0, TouchBeginResult::SharedWait { readers: true, .. }) => {}
            (4, TouchBeginResult::Done { grant_mask, .. }) => assert_ne!(grant_mask & 4, 0, "negative control grants"),
            (n, other) => panic!("neg {n}: {other:?}"),
        }
    }
}

/// SharedLinear -> PrivateTwin. The flip queues the host's swap; until it is done no job names the shared texture. After
/// it, CPU writes upload and GPU writes need a readback.
#[test]
fn shared_linear_to_tiled_alias() {
    let (mut coh, tid, sid) = sl40();
    let _ = coh.gpu_wrote_ep(tid, 1, 5);   // a pending writer of the shared texture at the flip
    assert_eq!(coh.sl_flip_handle(H_A), 1);
    assert!(!coh.is_shared_linear(tid) && !coh.stor_is_shared_linear(sid));
    assert_eq!(coh.sl_take_detached(), vec![(sid, H_A)], "the host must swap the exec texture");
    assert_eq!(part_state(&coh, sid, 0), PartState::Gpu, "a pending writer of the old texture stays pending (the swap copies it)");
    coh.sl_detach_done(sid, true);
    // A read of the pending part is now a PrivateTwin readback.
    match coh.touch_begin_page_ex(PA0, 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
        TouchBeginResult::Readback { items } => {
            let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
            coh.touch_readback_done_parts(1, &q);
        }
        other => panic!("{other:?}"),
    }
    // A CPU store and a sync now give an upload job. The first store into its Both bytes after the flip waits once for
    // the readers of the OLD shared texture.
    let pb = Box::new([3u8; 16384]);
    let (mut granted, mut old_waits) = (false, 0);
    for first in [true, false, false, false] {
        match coh.touch_begin_page_ex(PA0, 0, true, first, false, SL_VA_A + 8, 4, false, true, false, Some(&pb), None) {
            TouchBeginResult::Done { .. } => { granted = true; break; }
            TouchBeginResult::Readback { items } => {
                let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
                coh.touch_readback_done_parts(1, &q);
            }
            TouchBeginResult::SharedWait { items, readers: true } => {
                old_waits += 1;
                let arm: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize)).collect();
                coh.sl_wait_begin(&arm);
                let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
                let _ = coh.touch_shared_done(&q, true, true);
            }
            other => panic!("{other:?}"),
        }
    }
    assert!(granted);
    assert_eq!(old_waits, 1, "one old-readers wait after the host-request flip");
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.iter().any(|c| c.stor_id == sid && (c.parts | c.merges) & 1 != 0), "PrivateTwin upload: {ch:?}");
    assert!(coh.sl_stats()[SL_TO_PRIVATE] == 1);
    // A refused swap keeps the storage pending: no job may name the still-shared texture.
    let (mut coh2, tid2, sid2) = sl40();
    let _ = tid2;
    assert_eq!(coh2.sl_flip_handle(H_A), 1);
    let _ = coh2.sl_take_detached();
    coh2.sl_detach_done(sid2, false);
    assert!(coh2.sl_take_detached().is_empty());
    coh.assert_invariants();
}

/// A remap of a SharedLinear storage's page flips it for good, also if the old page comes back: the texture views the OLD
/// physical page. Planted fault: neg_sl 1.
#[test]
fn shared_linear_remap_aba_invalidates() {
    for neg in [0u32, 1] {
        let (mut coh, tid, sid) = sl40();
        coh.neg_sl = neg;
        let (mut ch, mut mk, mut dm) = (Vec::new(), Vec::new(), Vec::new());
        coh.mapped_apply_page_with_skip(SL_VA_A, PA1, true, |_| false, &mut ch, &mut mk, &mut dm);
        if neg == 0 {
            assert!(!coh.is_shared_linear(tid), "remap flips");
            assert_eq!(coh.sl_take_detached(), vec![(sid, H_A)]);
            coh.sl_detach_done(sid, true);
        } else {
            assert!(coh.is_shared_linear(tid), "negative control keeps the stale binding");
        }
        coh.mapped_apply_page_with_skip(SL_VA_A, PA0, true, |_| false, &mut ch, &mut mk, &mut dm);   // ABA: back to the original page
        assert_eq!(coh.is_shared_linear(tid), neg != 0, "never SharedLinear again after a remap (ABA)");
        assert!(coh.sl_stats()[SL_TO_PRIVATE] == if neg == 0 { 1 } else { 0 });
    }
}

/// A failed or recovered producer is never published as clean.
#[test]
fn recovered_writer_failed() {
    // (a) A dynamic writer (own slot) failed: counted, and the storage's next scope is unknown.
    let (mut coh, tid, sid) = sl40();
    assert!(coh.gpu_wrote_done_sl_ex(tid, 40, true, &mut Vec::new()));
    assert_eq!(coh.sl_stats()[SL_FAILED], 1);
    let (_, fl, _) = coh.readback_scope(&[(sid, coh_wg(&coh, sid))]);
    assert_ne!(fl & RB_SCOPE_UNKNOWN, 0, "poisoned");
    // (b) A target writer (marked at put, no slot) failed at retire: sl_note_failed flags it, and the next publish
    // reports it once.
    let (mut coh, tid, sid) = sl40();
    let _ = coh.gpu_wrote_ep(tid, 1, 50);
    assert_eq!(coh.sl_note_failed(60), 0, "a ticket after the writer's epoch is not it");
    assert_eq!(coh.sl_note_failed(50), 1);
    let s = coh.sl_stats()[SL_FAILED];
    let items = match coh.touch_begin_page_ex(PA0, 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
        TouchBeginResult::SharedWait { items, .. } => items,
        other => panic!("{other:?}"),
    };
    let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
    let _ = coh.touch_shared_done(&q, false, true);
    assert_eq!(coh.sl_stats()[SL_FAILED], s + 1, "the flag is reported at the publish");
    let _ = sid;
    // (c) the host's producer wait says failed: reported.
    let (mut coh, tid, _sid) = sl40();
    let _ = coh.gpu_wrote_ep(tid, 1, 9);
    let items = match coh.touch_begin_page_ex(PA0, 1, false, true, false, SL_VA_A + PART_BYTES, 4, false, true, false, None, None) {
        TouchBeginResult::SharedWait { items, .. } => items,
        other => panic!("{other:?}"),
    };
    let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
    let _ = coh.touch_shared_done(&q, false, false);
    assert_eq!(coh.sl_stats()[SL_FAILED], 1);
    // (d) flipped before the failed writer retired: reported at note time even though a readback published it.
    let (mut coh, tid, sid) = sl40();
    let _ = coh.gpu_wrote_ep(tid, 1, 20);
    let _ = coh.sl_flip_handle(H_A);
    coh.sl_detach_done(sid, true);
    if let TouchBeginResult::Readback { items } = coh.touch_begin_page_ex(PA0, 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
        let q: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
        coh.touch_readback_done_parts(1, &q);
    }
    let s = coh.sl_stats()[SL_FAILED];
    assert!(coh.sl_note_failed(20) >= 1);
    assert!(coh.sl_stats()[SL_FAILED] > s);
}

/// A SharedLinear `Gpu` part keeps MEM_R and never gets MEM_W: a read touch (an old PTE) is Done at once. Planted fault
/// neg_sl 512 (grants W).
#[test]
fn sl_direct_read_gpu_part_grants_r_not_w() {
    for neg in [0u32, 512] {
        let (mut coh, tid, sid) = sl40_mode(true);
        coh.neg_sl = neg;
        let marks = coh.gpu_wrote_ep(tid, 1, 5);
        assert_eq!(marks.len(), 3);
        for p in 0..3 { assert_eq!(part_state(&coh, sid, p), PartState::Gpu); }
        if neg != 0 {
            assert!(marks.iter().all(|m| m.right & MEM_W != 0), "the mutant leaks W: {marks:?}");
            continue;
        }
        assert!(marks.iter().all(|m| m.right == MEM_R), "{marks:?}");
        for p in 0..3 { assert_eq!(coh.right_for(PA0, p), MEM_R); }
        match coh.touch_begin_page_ex(PA0, 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
            TouchBeginResult::Done { .. } => {}
            other => panic!("a direct read never waits: {other:?}"),
        }
        let st = coh.sl_stats();
        assert_eq!((st[SL_WAIT_READ], st[SL_DIRECT_MARKS]), (0, 1));
        assert_eq!(part_state(&coh, sid, 0), PartState::Gpu, "still a pending writer for CPU stores");
        coh.assert_invariants();
    }
}

/// Rights are still the intersection: a `Gpu` PrivateTwin (N in A's last part) or a `Meta` holder takes MEM_R away there.
/// Planted fault neg_sl 128 (R whatever else is in the part).
#[test]
fn sl_direct_read_pt_or_meta_sibling_still_revokes() {
    for neg in [0u32, 128] {
        let (mut coh, tid, _sid, ntid, _nsid) = sl40_with_pt_neighbor_mode(true);
        coh.neg_sl = neg;
        let nm = coh.gpu_wrote_ep(ntid, 1, 4);   // N: Gpu in part 2 (and 3)
        assert!(nm.iter().all(|m| m.right == 0));
        let am = coh.gpu_wrote_ep(tid, 1, 5);    // A: Gpu in parts 0..2
        let r2 = am.iter().find(|m| m.part == 2).unwrap().right;
        if neg == 0 {
            assert_eq!((coh.right_for(PA0, 2), r2), (0, 0), "N's Gpu bytes: no read of part 2");
            assert_eq!(coh.right_for(PA0, 0), MEM_R, "A alone: direct");
        } else {
            assert_ne!(r2 & MEM_R, 0, "the mutant leaks R over N");
        }
    }
    let (mut coh, tid, _sid, _ntid, nsid) = sl40_with_pt_neighbor_mode(true);
    coh.set_part_state(nsid, 0, 2, PartState::Meta);
    let _ = coh.gpu_wrote_ep(tid, 1, 5);
    assert_eq!(coh.right_for(PA0, 2), 0, "a Meta co-holder revokes the direct R");
    assert_eq!(coh.right_for(PA0, 1), MEM_R);
}

/// A GPU-visible SharedLinear readback surface that the CPU fills at boot waits for its readers and STAYS SharedLinear:
/// stores into all parts count as one episode, the sync settles them Both without a job and protects them again, a later
/// GPU write keeps MEM_R. Only the 8th episode flips it.
#[test]
fn shared_linear_keep_on_write_boot_init_stays_shared() {
    for direct in [true, false] {
        let (mut coh, tid, sid) = sl40_mode(direct);
        assert_eq!(coh.sl_keep_on_write(), SL_KEEP_ON_WRITE_DEFAULT, "keep-on-write is the core default");
        // A GPU clear marks part 1 pending, then the CPU writes the own bytes of all three parts.
        let _ = coh.gpu_wrote_ep(tid, 1, 9);
        let mut rw = 0;
        for p in 0..3usize {
            let (kind, _w, r) = store_until(&mut coh, p, SL_VA_A + p as u64 * PART_BYTES + 64, 4, true);
            assert_eq!(kind, "done", "part {p}");
            rw += r;
            assert!(coh.is_shared_linear(tid), "kept SharedLinear after the store into part {p}");
        }
        assert_eq!(rw, 1, "one readers wait drains all in-flight readers for the multi-part init (I2)");
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_KEPT], 1);
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0);
        assert!(!coh.sl_revokes_pending() && coh.sl_take_detached().is_empty(), "no flip, no swap");
        for p in 0..3 { assert_eq!(part_state(&coh, sid, p), PartState::Cpu); }
        // The submit's sync: Both, NO upload job, re-protected (a later store faults again).
        let ch = sync_now(&mut coh);
        assert!(ch.iter().all(|c| c.stor_id != sid), "SharedLinear: no upload job ({ch:?})");
        for p in 0..3 {
            assert_eq!(part_state(&coh, sid, p), PartState::Both);
            assert_eq!(coh.right_for(PA0, p) & MEM_W, 0, "part {p} re-protected");
        }
        // Then the GPU writes it every frame and the CPU only reads: no fault.
        for _ in 0..50 {
            let _ = coh.gpu_wrote_ep(tid, 1, 10);
            if direct { assert_eq!(coh.right_for(PA0, 1), MEM_R, "direct read, no demand readback"); }
        }
        assert!(coh.is_shared_linear(tid));
        coh.assert_invariants();
        // Episodes 2..7 keep it; the 8th flips it.
        let _ = sync_now(&mut coh);
        for ep in 2..=SL_KEEP_ON_WRITE_DEFAULT {
            let (kind, _w, r) = store_until(&mut coh, 0, SL_VA_A + 128 + 8 * u64::from(ep), 4, true);
            assert_eq!((kind, r), ("done", 1), "episode {ep}: one readers wait");
            let _ = host_shared_wait(&mut coh, &[], false);
            if ep < SL_KEEP_ON_WRITE_DEFAULT {
                assert!(coh.is_shared_linear(tid), "episode {ep} kept");
            } else {
                assert!(!coh.is_shared_linear(tid), "episode {ep}: the CPU-streamed texture flips");
            }
            let _ = sync_now(&mut coh);
        }
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_KEPT], 1 + u64::from(SL_KEEP_ON_WRITE_DEFAULT) - 2);
        coh.assert_invariants();
    }
}

/// A 256 KiB SharedLinear storage (16 parts, 4 pages).
fn sl256(direct: bool) -> (Coherence, u32, StorId, [u32; 4]) {
    let mut coh = Coherence::new();
    assert!(coh.set_sl_direct_read(direct));
    let pages = [600u32, 601, 602, 603];
    let bytes = 256 * 1024u64;
    let (tid, sid, fresh) = coh.add_ex(
        layout(SL_VA_A, bytes, 1024),
        Some(Box::new(tex_all(bytes, 1024))),
        H_A, 0, true, &pages, true,
    ).expect("add 256 KiB SL");
    assert!(fresh && coh.is_shared_linear(tid) && coh.stor_is_shared_linear(sid));
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Cpu, &[]);
    coh.unpin_stor(sid);
    let _ = sync_now(&mut coh);
    (coh, tid, sid, pages)
}

/// One CPU store on an arbitrary `(page, part)` through the fault loop. Returns (kind, waits, rwaits, grant_mask).
fn store_page_until(coh: &mut Coherence, page: u32, part: usize, fva: u64, fbytes: u32) -> (&'static str, u32, u32, u8) {
    let pb = Box::new([9u8; 16384]);
    let (mut waits, mut rwaits) = (0, 0);
    for k in 0..8 {
        match coh.touch_begin_page_ex(page, part, true, k == 0, true, fva, fbytes, true, true, false, Some(&pb), None) {
            TouchBeginResult::Done { grant_mask, .. } => return ("done", waits, rwaits, grant_mask),
            TouchBeginResult::ByHand => return ("byhand", waits, rwaits, 0),
            TouchBeginResult::SharedWait { items, readers } => {
                waits += 1;
                rwaits += u32::from(readers);
                let _ = host_shared_wait(coh, &items, readers);
            }
            TouchBeginResult::WaitTurn => { let _ = host_shared_wait(coh, &[], false); }
            other => panic!("store_page_until: {other:?}"),
        }
    }
    panic!("store_page_until never resolved");
}

/// A 16-part memset BEFORE any GPU use counts no episode, in one go (one wait in all) and with a sync after every part.
/// Another one AFTER a GPU use counts at most one. The storage stays SharedLinear.
#[test]
fn sl_keep_multi_page_boot_memset_zero_flips() {
    // A: in one go: 1 wait, no episode, no flip.
    {
        let (mut coh, tid, sid, pages) = sl256(true);
        let mut total_rwaits = 0u32;
        for (si, &pg) in pages.iter().enumerate() {
            let va = SL_VA_A + (si as u64) * MEM_PAGE;
            let (kind, _w, r, mask) = store_page_until(&mut coh, pg, 0, va, 4096);
            assert_eq!(kind, "done");
            assert_eq!(mask, 0xF, "all 4 parts of page {si} batch-granted in one mprotect");
            total_rwaits += r;
        }
        assert_eq!(total_rwaits, 1, "entire 256 KiB boot memset pays at most 1 readers wait");
        assert!(coh.is_shared_linear(tid));
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0);
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0);
        let (gpu_gen, last_gen, episodes, wr_all_ok) = coh.test_sl_pingpong(sid).unwrap();
        assert_eq!((gpu_gen, last_gen, episodes, wr_all_ok), (0, 0, 0, true));
        coh.assert_invariants();
    }
    // B: with a sync after EVERY part, then 1 GPU write and the same again: stays SharedLinear, 1 episode.
    for direct in [true, false] {
        let (mut coh, tid, sid, pages) = sl256(direct);
        for part_idx in 0..16usize {
            let si = part_idx / 4;
            let p = part_idx % 4;
            let fva = SL_VA_A + (part_idx as u64) * PART_BYTES;
            let (kind, _w, _r, _m) = store_page_until(&mut coh, pages[si], p, fva, 4096);
            assert_eq!(kind, "done");
            assert!(coh.is_shared_linear(tid), "boot memset part {part_idx} must never flip");
            // A submit of something else settles the part in the middle of the memset.
            let ch = sync_now(&mut coh);
            assert!(ch.is_empty(), "SharedLinear: 0 upload jobs");
        }
        assert!(coh.is_shared_linear(tid), "still SharedLinear after 16-part boot memset with 16 syncs");
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0);
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0);
        assert_eq!(coh.test_sl_pingpong(sid).unwrap().2, 0, "0 ping-pong episodes before GPU use");

        // 1 GPU write, then a full memset with a sync after every part.
        let _ = coh.gpu_wrote_ep(tid, 1, 42);
        for part_idx in 0..16usize {
            let si = part_idx / 4;
            let p = part_idx % 4;
            let fva = SL_VA_A + (part_idx as u64) * PART_BYTES;
            let (kind, _w, _r, _m) = store_page_until(&mut coh, pages[si], p, fva, 4096);
            assert_eq!(kind, "done");
            assert!(coh.is_shared_linear(tid), "post-GPU-use memset part {part_idx} must stay SharedLinear");
            let _ = sync_now(&mut coh);
        }
        assert!(coh.is_shared_linear(tid));
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0);
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0);
        let (gpu_gen, last_gen, episodes, _) = coh.test_sl_pingpong(sid).unwrap();
        assert_eq!((gpu_gen, last_gen, episodes), (1, 1, 1), "entire 16-part memset after 1 GPU use = 1 episode");
        coh.assert_invariants();
    }
}

/// 8 cycles of GPU use and CPU writes over several pages, with a GPU that only reads and with one that writes:
/// SharedLinear for cycles 1..7, flipped in the 8th.
#[test]
fn sl_keep_repeated_pingpong_eventually_flips() {
    // A: the GPU reads, the CPU writes (no gpu_wrote_ep), as with streamed uploads.
    {
        let (mut coh, tid, sid, pages) = sl256(true);
        // First upload of all 4 pages (no episode).
        for (si, &pg) in pages.iter().enumerate() {
            let _ = store_page_until(&mut coh, pg, 0, SL_VA_A + (si as u64) * MEM_PAGE, 4096);
        }
        let _ = sync_now(&mut coh);
        assert_eq!(coh.test_sl_pingpong(sid).unwrap().2, 0, "boot init = 0 ping-pong episodes");
        assert!(coh.is_shared_linear(tid));

        // Cycles 1..7 kept, the 8th flips.
        for cycle in 1..=SL_KEEP_ON_WRITE_DEFAULT {
            for (si, &pg) in pages.iter().enumerate() {
                let (kind, _w, _r, _m) = store_page_until(&mut coh, pg, 0, SL_VA_A + (si as u64) * MEM_PAGE, 4096);
                assert_eq!(kind, "done");
            }
            if cycle < SL_KEEP_ON_WRITE_DEFAULT {
                assert!(coh.is_shared_linear(tid), "GPU-read ping-pong cycle {cycle} must stay SharedLinear");
                assert_eq!(coh.test_sl_pingpong(sid).unwrap().2, cycle);
            } else {
                assert!(!coh.is_shared_linear(tid), "GPU-read ping-pong cycle {cycle} must flip to PrivateTwin");
            }
            let _ = sync_now(&mut coh);
        }
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 1);
        coh.assert_invariants();
    }
    // B: the GPU writes, the CPU writes another page each cycle.
    {
        let (mut coh, tid, sid, pages) = sl256(true);
        for cycle in 1..=SL_KEEP_ON_WRITE_DEFAULT {
            let _ = coh.gpu_wrote_ep(tid, 1, 100 + u64::from(cycle));
            // Another page each cycle: the count works across parts too.
            let si = ((cycle - 1) as usize) % pages.len();
            let (kind, _w, r, _m) = store_page_until(&mut coh, pages[si], 0, SL_VA_A + (si as u64) * MEM_PAGE, 4096);
            assert_eq!((kind, r), ("done", 1), "cycle {cycle}: must wait readers (I2)");
            if cycle < SL_KEEP_ON_WRITE_DEFAULT {
                assert!(coh.is_shared_linear(tid), "GPU-write ping-pong cycle {cycle} must stay SharedLinear");
                assert_eq!(coh.test_sl_pingpong(sid).unwrap().2, cycle);
            } else {
                assert!(!coh.is_shared_linear(tid), "GPU-write ping-pong cycle {cycle} must flip to PrivateTwin");
            }
            let _ = sync_now(&mut coh);
        }
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 1);
        coh.assert_invariants();
    }
}

/// The wait for readers comes with every such write AND with the very first one (`sl_gpu_use_gen == 0`). Planted faults
/// that skip it (`neg_sl` 8192, 32768, 65536) are caught.
#[test]
fn sl_keep_in_flight_reader_always_waits() {
    // 1. Real code: the first write waits for the readers, and so does the next write to ANY part after every sync.
    {
        let (mut coh, tid, sid, pages) = sl256(true);
        assert_eq!(coh.test_sl_pingpong(sid).unwrap().0, 0, "fresh storage: sl_gpu_use_gen == 0");
        let (kind, _w, r0, _m) = store_page_until(&mut coh, pages[0], 0, SL_VA_A, 4);
        assert_eq!((kind, r0), ("done", 1), "I2: gen-0 first write MUST wait potential in-flight GPU readers");
        // The sync clears sl_wr_all_ok: a write to a page not touched yet must wait again.
        let _ = sync_now(&mut coh);
        assert!(!coh.test_sl_pingpong(sid).unwrap().3, "sync must clear sl_wr_all_ok");
        let (kind, _w, r1, _m) = store_page_until(&mut coh, pages[1], 0, SL_VA_A + MEM_PAGE, 4);
        assert_eq!((kind, r1), ("done", 1), "I2: post-sync write to untouched page MUST wait new GPU readers");
        // So does every cycle with a GPU write.
        let _ = sync_now(&mut coh);
        for c in 1..4u64 {
            let _ = coh.gpu_wrote_ep(tid, 1, 10 + c);
            let (kind, _w, rc, _m) = store_page_until(&mut coh, pages[0], 0, SL_VA_A, 4);
            assert_eq!((kind, rc), ("done", 1), "I2: ping-pong cycle {c} MUST wait readers");
            let _ = sync_now(&mut coh);
        }
        assert!(coh.is_shared_linear(tid));
        coh.assert_invariants();
    }
    // 2. neg_sl 65536: no wait when `sl_gpu_use_gen == 0`.
    {
        let (mut coh, _tid, _sid, pages) = sl256(true);
        coh.neg_sl = 65536;
        let (kind, _w, r0, _m) = store_page_until(&mut coh, pages[0], 0, SL_VA_A, 4);
        assert_eq!((kind, r0), ("done", 0), "mutant 65536 skips gen-0 readers wait (caught by oracle I2)");
    }
    // 3. neg_sl 32768: `sl_wr_all_ok` survives `settle_slot`.
    {
        let (mut coh, _tid, _sid, pages) = sl256(true);
        coh.neg_sl = 32768;
        let (_, _, r0, _) = store_page_until(&mut coh, pages[0], 0, SL_VA_A, 4);
        assert_eq!(r0, 1);
        let _ = sync_now(&mut coh);
        let (kind, _w, r1, _m) = store_page_until(&mut coh, pages[1], 0, SL_VA_A + MEM_PAGE, 4);
        assert_eq!((kind, r1), ("done", 0), "mutant 32768 skips post-sync readers wait (caught by oracle I2)");
    }
}

/// Planted fault neg_sl 8192: an own-bytes store that keeps the storage shared is granted WITHOUT the wait, so a GPU
/// reader could see torn bytes. With keep-on-write 0 it flips instead.
#[test]
fn shared_linear_keep_on_write_negative_control_and_off() {
    for neg in [0u32, 8192] {
        let (mut coh, tid, _sid) = sl40_mode(true);
        coh.neg_sl = neg;
        let (kind, _w, rwaits) = store_until(&mut coh, 0, SL_VA_A + 64, 4, true);
        assert_eq!(kind, "done");
        assert!(coh.is_shared_linear(tid));
        if neg == 0 { assert_eq!(rwaits, 1, "kept, after the readers wait"); } else { assert_eq!(rwaits, 0, "mutant: no wait"); }
    }
    let (mut coh, tid, _sid) = sl40_mode(true);
    coh.set_sl_keep_on_write(0);
    let (kind, _w, rwaits) = store_until(&mut coh, 0, SL_VA_A + 64, 4, true);
    assert_eq!((kind, rwaits), ("done", 1));
    assert!(!coh.is_shared_linear(tid), "keep-on-write 0: flip at the first own-bytes store");
    assert_eq!(coh.sl_stats()[SL_CPU_WRITE_KEPT], 0);
}

/// A CPU store into SharedLinear bytes still faults, waits for the pending writer and then once for the readers, and
/// flips the storage; its other `Gpu` parts lose MEM_R.
#[test]
fn sl_direct_read_cpu_write_still_faults_waits_and_flips() {
    let (mut coh, tid, _sid) = sl40_mode(true);
    coh.set_sl_keep_on_write(0);   // flip at once
    let _ = coh.gpu_wrote_ep(tid, 1, 9);
    assert_eq!(coh.right_for(PA0, 1), MEM_R, "R only: a store faults");
    let (kind, waits, rwaits) = store_until(&mut coh, 1, SL_VA_A + PART_BYTES + 32, 4, true);
    assert_eq!((kind, waits, rwaits), ("done", 2, 1), "the writer, then the readers once");
    assert!(!coh.is_shared_linear(tid));
    assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
    assert!(coh.sl_revokes_pending());
    let mut mk = Vec::new();
    let n = coh.sl_take_revokes(&mut mk);
    assert_eq!(n, 2, "parts 0 and 2 were Gpu: {mk:?}");
    assert!(mk.iter().all(|m| m.right == 0 && m.part != 1));
    assert_eq!((coh.right_for(PA0, 0), coh.right_for(PA0, 2)), (0, 0));
    assert_eq!(coh.right_for(PA0, 1), MEM_RW, "the stored part is the CPU's");
}

/// A flip at the host's request takes MEM_R from every `Gpu` part before the swap. Planted fault neg_sl 256: no marks.
#[test]
fn sl_direct_read_flip_revokes_r() {
    for neg in [0u32, 256] {
        let (mut coh, tid, sid) = sl40_mode(true);
        coh.neg_sl = neg;
        let _ = coh.gpu_wrote_ep(tid, 1, 5);
        assert_eq!(coh.right_for(PA0, 0), MEM_R);
        assert_eq!(coh.sl_flip_handle(H_A), 1);
        let mut mk = Vec::new();
        let n = coh.sl_take_revokes(&mut mk);
        assert_eq!(coh.right_for(PA0, 0), 0, "PrivateTwin Gpu: no access");
        if neg == 0 {
            assert_eq!((n, mk.len()), (3, 3));
            assert!(mk.iter().all(|m| m.right == 0));
            assert_eq!(coh.sl_stats()[SL_FLIP_REVOKES], 3);
        } else {
            assert_eq!((n, mk.len()), (0, 0), "the mutant leaves mem's R in place");
        }
        assert_eq!(coh.sl_take_detached(), vec![(sid, H_A)]);
        coh.sl_detach_done(sid, true);
    }
    // A flip with no Gpu part revokes nothing (its Both parts are readable either way).
    let (mut coh, _tid, _sid) = sl40_mode(true);
    assert_eq!(coh.sl_flip_handle(H_A), 1);
    let mut mk = Vec::new();
    assert_eq!(coh.sl_take_revokes(&mut mk), 0);
    // Without direct reads there is nothing to take away.
    let (mut coh, tid, _sid) = sl40_mode(false);
    let _ = coh.gpu_wrote_ep(tid, 1, 5);
    assert_eq!(coh.sl_flip_handle(H_A), 1);
    assert!(!coh.sl_revokes_pending());
}

/// Direct reads off: a SharedLinear `Gpu` part has no access, so a read faults and waits for the producer. The
/// mode is fixed once a SharedLinear storage exists.
#[test]
fn sl_direct_read_off_restores_strict_none() {
    let (mut coh, tid, _sid) = sl40_mode(false);
    assert!(!coh.sl_direct_read());
    let mk = coh.gpu_wrote_ep(tid, 1, 5);
    assert!(mk.iter().all(|m| m.right == 0), "{mk:?}");
    match coh.touch_begin_page_ex(PA0, 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
        TouchBeginResult::SharedWait { readers: false, .. } => {}
        other => panic!("{other:?}"),
    }
    assert!(!coh.set_sl_direct_read(true), "refused: a SharedLinear storage exists");
    assert!(coh.set_sl_direct_read(false), "no change: fine");
    let fresh = Coherence::new();
    assert!(fresh.sl_direct_read(), "production default: on");
}

/// Without direct reads a finished writer settles the storage's `Gpu` parts back to `Both` (R marks) if no newer write is
/// pending; never with a newer one or a failed writer, and never in direct mode.
#[test]
fn sl_fault_gated_done_settles_to_both() {
    let (mut coh, tid, sid) = sl40_mode(false);
    let _ = coh.gpu_wrote_ep(tid, 1, 10);
    let mut mk = Vec::new();
    assert!(coh.gpu_wrote_done_sl_ex(tid, 12, false, &mut mk));
    assert_eq!(mk.len(), 3);
    assert!(mk.iter().all(|m| m.right == MEM_R));
    for p in 0..3 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    assert_eq!(coh.sl_stats()[SL_DONE_SETTLED], 3);
    let _ = coh.gpu_wrote_ep(tid, 1, 20);          // a newer pending writer
    let mut mk = Vec::new();
    assert!(coh.gpu_wrote_done_sl_ex(tid, 15, false, &mut mk));
    assert!(mk.is_empty() && part_state(&coh, sid, 0) == PartState::Gpu, "an older completion never settles it");
    let mut mk = Vec::new();
    assert!(coh.gpu_wrote_done_sl_ex(tid, 25, true, &mut mk));
    assert!(mk.is_empty(), "a failed writer never settles");
    let (mut coh, tid, sid) = sl40_mode(true);
    let _ = coh.gpu_wrote_ep(tid, 1, 10);
    let mut mk = Vec::new();
    assert!(coh.gpu_wrote_done_sl_ex(tid, 12, false, &mut mk));
    assert!(mk.is_empty() && part_state(&coh, sid, 0) == PartState::Gpu, "direct mode: readable already, no settle");
}

/// A 64 KiB PrivateTwin storage at SL_VA_B on SL_PART, settled (all Both).
fn pt64() -> (Coherence, u32, StorId) {
    let mut coh = Coherence::new();
    let (tid, sid, _) = coh.add_ex(layout(SL_VA_B, 64 * 1024, 256), Some(Box::new(tex_all(64 * 1024, 256))), H_B, 0, true, &[SL_PART], false)
        .expect("add");
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Cpu, &[]);
    coh.unpin_stor(sid);
    let _ = sync_now(&mut coh);
    for p in 0..4 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    (coh, tid, sid)
}

/// A tag-3 mark on a `Cpu` PrivateTwin part keeps both sides: the part goes `Gpu` (no access) with the CPU's snapshot as
/// a pending merge. The next sync uploads exactly the CPU's changes and the part stays `Gpu`; a read then exports the
/// twin. A read before that sync carries the merge itself. Planted fault neg_sl 1024: the mark is dropped and the GPU's
/// bytes are lost.
#[test]
fn pt_cpu_part_gpu_mark_keeps_both_sides() {
    for neg in [0u32, 1024] {
        let (mut coh, tid, sid) = pt64();
        coh.neg_sl = neg;
        let pb = Box::new([0u8; 16384]);
        match coh.touch_begin_page_ex(SL_PART, 0, true, true, false, SL_VA_B + 8, 4, false, true, false, Some(&pb), None) {
            TouchBeginResult::Done { .. } => {}
            other => panic!("{other:?}"),
        }
        assert_eq!(part_state(&coh, sid, 0), PartState::Cpu);
        let mk = coh.gpu_wrote_ep(tid, 3, 7);   // a dynamic writer's ticket-end mark (its bytes are in the twin)
        if neg != 0 {
            assert!(mk.iter().all(|m| m.part != 0), "the mutant drops the Cpu part's mark");
            let _ = sync_now(&mut coh);
            assert_eq!(part_state(&coh, sid, 0), PartState::Both, "the old gap: Both without the GPU bytes");
            continue;
        }
        assert!(mk.iter().any(|m| m.part == 0 && m.right == 0), "{mk:?}");
        assert_eq!(part_state(&coh, sid, 0), PartState::Gpu);
        assert_eq!(coh.pt_stats()[PT_CPU_MARK_MERGED], 1);
        // A read before the next sync: the readback item carries the merge (diff upload first, then the export).
        match coh.touch_begin_page_ex(SL_PART, 0, false, true, false, SL_VA_B + 64, 4, false, true, false, None, None) {
            TouchBeginResult::Readback { items } => assert!(items.iter().any(|it| it.part == 0 && it.has_merge), "{items:?}"),
            other => panic!("{other:?}"),
        }
        // (That readback is dropped here; the part is still Gpu and the sync takes the merge.)
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let _ = coh.sync_begin(&mut ch, &mut mk);
        let c = ch.iter().find(|c| c.stor_id == sid).expect("the merge upload");
        assert_eq!((c.merges & 1, c.parts & 1), (1, 0));
        let mut cpu = [0u8; 16384];
        cpu[8] = 0x5a;   // the CPU's store since the snapshot
        let ranges = coh.diff_merge(sid, 0, 0, &cpu, true);
        assert!(!ranges.is_empty() && ranges[0].0 <= 8 && ranges[0].1 > 8, "{ranges:?}");
        coh.handed_done();
        assert_eq!(part_state(&coh, sid, 0), PartState::Gpu, "the twin holds both: still Gpu");
        assert_eq!(coh.pt_stats()[PT_CPU_MARK_SYNCED], 1);
        assert!(mk.iter().all(|m| m.part != 0 || m.page != SL_PART), "no access change for the merged part: {mk:?}");
    }
}

/// Before a remap of a PrivateTwin's page every `Gpu` part is listed for export to the OLD page. Nothing for SharedLinear
/// storages, for an unchanged mapping, or for parts that are not `Gpu`. Planted fault neg_sl 2048: no export.
#[test]
fn pt_remap_exports_gpu_parts_to_old_page() {
    for neg in [0u32, 2048] {
        let (mut coh, tid, sid) = pt64();
        coh.neg_sl = neg;
        let _ = coh.gpu_wrote_ep(tid, 1, 3);
        let items = coh.remap_export_items(SL_VA_B, PA1);
        if neg != 0 { assert!(items.is_empty()); continue; }
        assert_eq!(items.len(), 4);
        assert!(items.iter().all(|it| it.stor_id == sid && it.page == SL_PART && !it.has_merge));
        assert_eq!(coh.pt_stats()[PT_REMAP_EXPORTS], 4);
        assert!(coh.remap_export_items(SL_VA_B, SL_PART).is_empty(), "same page: nothing");
        let (mut ch, mut mk, mut dm) = (Vec::new(), Vec::new(), Vec::new());
        coh.mapped_apply_page_with_skip(SL_VA_B, PA1, true, |_| false, &mut ch, &mut mk, &mut dm);
        assert!(coh.remap_export_items(SL_VA_B, SL_PART).is_empty(), "after the remap: Cpu on the new page");
    }
    let (mut coh, tid, _sid) = sl40_mode(true);
    let _ = coh.gpu_wrote_ep(tid, 1, 3);
    assert!(coh.remap_export_items(SL_VA_A, PA1).is_empty(), "SharedLinear: the old page holds the bytes already");
}

const VA_RO: u64 = 0x7_2000_0000;

/// One storage of `bytes` at `va` on `pages`, started Cpu (CPU-written, nothing uploaded yet), unpinned.
fn ro_add(coh: &mut Coherence, va: u64, bytes: u64, h: u32, writable: bool, pages: &[u32], sl: bool) -> (u32, StorId, Vec<CohMark>) {
    let (tid, sid, fresh) = coh.add_ex(layout(va, bytes, 256), Some(Box::new(tex_all(bytes, 256))), h, 0, writable, pages, sl)
        .expect("add");
    assert!(fresh);
    let mut mk = Vec::new();
    if let CurrentBeginResult::Ready { marks, .. } = coh.current_begin(sid, false) { mk.extend(marks); }
    let (m2, _) = coh.current_finish(sid, PartState::Cpu, &[]);
    mk.extend(m2);
    coh.unpin_stor(sid);
    (tid, sid, mk)
}

#[test]
fn map_fence_acquire_release_blocks_new_busy_and_reports_existing() {
    let mut coh = Coherence::new();
    let va_a = 0x7_4000_0000u64;
    let va_b = 0x7_4001_0000u64;
    let va_sl = 0x7_4010_0000u64;
    // 2-page PrivateTwin storage at [va_a, va_a + 128K) on pages 700, 701; GPU-written so reads trigger Readback.
    let (tid, _sid, _) = ro_add(&mut coh, va_a, 2 * MEM_PAGE, 1101, true, &[700, 701], false);
    let _ = sync_now(&mut coh);
    let _ = coh.gpu_wrote_ep(tid, 1, 10);
    // 1-page SharedLinear storage at va_sl on page 702 (Both -> own-bytes write triggers SharedWait).
    let (_sl_tid, _sl_sid, _) = ro_add(&mut coh, va_sl, MEM_PAGE, 1102, true, &[702], true);
    let _ = sync_now(&mut coh);

    // 1. A fence on va_b (second page of sid) and va_sl: nothing is busy, so true.
    assert!(!coh.map_fence_active());
    assert!(coh.map_fence_acquire(101, &[(va_b, 1), (va_sl, 1)]));
    assert!(coh.map_fence_active());

    // 2. A new touch on a fenced PrivateTwin address returns WaitTurn.
    let pb = Box::new([0u8; 16384]);
    match coh.touch_begin_page_ex(701, 0, false, true, false, va_b + 16, 4, false, true, false, Some(&pb), None) {
        TouchBeginResult::WaitTurn => {}
        other => panic!("expected WaitTurn on fenced PrivateTwin VA, got {other:?}"),
    }
    assert!(!coh.mapped_va_is_busy(va_b), "fenced VA must stay busy == 0");

    // 3. So does one on a fenced SharedLinear address.
    match coh.touch_begin_page_ex(702, 0, true, true, true, va_sl + 16, 4, true, true, false, Some(&pb), None) {
        TouchBeginResult::WaitTurn => {}
        other => panic!("expected WaitTurn on fenced SharedLinear VA, got {other:?}"),
    }
    assert!(!coh.mapped_va_is_busy(va_sl), "fenced SharedLinear VA must stay busy == 0");

    // 4. A touch on va_a, which is NOT fenced, takes busy ONLY there, not on its fenced sibling va_b.
    let rb_items = match coh.touch_begin_page_ex(700, 0, false, true, false, va_a + 16, 4, false, true, true, Some(&pb), None) {
        TouchBeginResult::Readback { items } => items,
        other => panic!("expected Readback on unfenced va_a, got {other:?}"),
    };
    assert!(rb_items.iter().all(|it| it.slot_idx == 0), "coalescing must skip fenced sibling slot va_b: {rb_items:?}");
    assert!(coh.mapped_va_is_busy(va_a));
    assert!(!coh.mapped_va_is_busy(va_b));

    // 5. A second fence on va_a while it is busy: false, and it STAYS armed.
    assert!(!coh.map_fence_acquire(202, &[(va_a, 1)]));
    // While 202 is armed, a new current_begin over va_a returns WaitTurn.
    let (_tid2, sid2, fresh2) = coh.add_ex(layout(va_a, MEM_PAGE, 512), Some(Box::new(tex_all(MEM_PAGE, 512))), 1103, 0, false, &[700], false).unwrap();
    assert!(fresh2);
    assert!(matches!(coh.current_begin(sid2, false), CurrentBeginResult::WaitTurn));

    // Clearing fence 101 leaves 202 armed.
    assert!(coh.map_fence_release(101));
    assert!(coh.map_fence_active());

    // Once the holder of va_a has finished, fence 202 can be taken again.
    let done_parts: Vec<(StorId, u32, usize, u64)> = rb_items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
    coh.touch_readback_done_parts(1, &done_parts);
    assert!(!coh.mapped_va_is_busy(va_a));
    assert!(coh.map_fence_acquire(202, &[(va_a, 1)]), "fence 202 must succeed once existing busy holder drained");
    // Even without a busy slot, fence 202 blocks current_begin on va_a until it is cleared.
    assert!(matches!(coh.current_begin(sid2, false), CurrentBeginResult::WaitTurn));
    assert!(coh.map_fence_release(202));
    assert!(!coh.map_fence_active());

    // Then current_begin succeeds.
    match coh.current_begin(sid2, false) {
        CurrentBeginResult::Ready { olds, .. } => {
            let old_tuples: Vec<(StorId, u32, u8)> = olds.iter().map(|o| (o.stor_id, o.slot_idx, o.part)).collect();
            let _ = coh.current_finish(sid2, PartState::Cpu, &old_tuples);
            coh.unpin_stor(sid2);
        }
        other => panic!("expected Ready after fence release, got {other:?}"),
    }
    coh.assert_invariants();
}

/// No row, a newer texture on the same bytes, an unviewed mip: a queued read-only texture converts at the next sync all
/// the same, and at once when its page is mapped anew.
#[test]
fn read_only_textures_convert_at_the_next_sync_and_on_a_map() {
    let mut coh = Coherence::new();
    let va = 0x7_6000_0000u64;
    let (_, s_old, _) = ro_add(&mut coh, va, MEM_PAGE, 1301, false, &[900], false);
    let (t_new, s_new, _) = coh.add_ex(layout(va, MEM_PAGE, 512), Some(Box::new(tex_all(MEM_PAGE, 512))), 1302, 0, false, &[900], false).unwrap();
    let _ = coh.current_begin(s_new, false);
    let _ = coh.current_finish(s_new, PartState::Cpu, &[]);
    coh.unpin_stor(s_new);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_one_mips(t_new, 1, &mut ch, &mut mk);
    ch.clear();
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.iter().any(|c| c.stor_id == s_old), "{ch:?}");
    assert!(!coh.has_todo());
    let (mut ch, mut dm) = (Vec::new(), Vec::new());
    coh.mapped_apply_page_with_skip(va, 910, false, |_| true, &mut ch, &mut mk, &mut dm);
    for sid in [s_old, s_new] {
        assert!(ch.iter().any(|c| c.stor_id == sid), "{ch:?}");
        for p in 0..4 { assert_eq!(coh.test_slot_part(sid, 0, p).unwrap().0, PartState::Both); }
    }
    coh.assert_invariants();
}

#[test]
fn export_gpu_raw_page_sl_skip_coalesce_and_both() {
    {
        let mut coh = Coherence::new();

        let va_sl = 0x7_7000_0000u64;
        let va_pt = 0x7_7001_0000u64;
        let pg_sl = 950u32;
        let pg_pt = 951u32;

        // 1. SharedLinear 64 KiB writable texture on pg_sl, marked GPU-written (all 4 parts Gpu).
        let (t_sl, s_sl, _) = ro_add(&mut coh, va_sl, MEM_PAGE, 1401, true, &[pg_sl], true);
        let _ = sync_now(&mut coh);
        let _ = coh.gpu_wrote_ep(t_sl, 1, 10);
        assert!(coh.is_shared_linear(t_sl));
        for p in 0..4 { assert_eq!(coh.test_slot_part(s_sl, 0, p).unwrap().0, PartState::Gpu); }

        // 2. PrivateTwin 64 KiB writable texture on pg_pt, marked GPU-written (all 4 contiguous 16 KiB parts Gpu).
        let (t_pt, s_pt, _) = ro_add(&mut coh, va_pt, MEM_PAGE, 1402, true, &[pg_pt], false);
        let _ = sync_now(&mut coh);
        let _ = coh.gpu_wrote_ep(t_pt, 1, 11);
        for p in 0..4 { assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Gpu); }

        // The SharedLinear page:
        let (mut jobs_sl, mut mk_sl) = (Vec::new(), Vec::new());
        coh.export_gpu_raw_page(pg_sl, 0, MEM_PAGE, &mut jobs_sl, &mut mk_sl);
        assert!(jobs_sl.is_empty(), "SharedLinear must emit 0 raw export jobs (already in guest RAM)");

        // The PrivateTwin page (4 contiguous Gpu parts):
        let jobs_before = coh.counts().jobs_to_title;
        let (mut jobs_pt, mut mk_pt) = (Vec::new(), Vec::new());
        coh.export_gpu_raw_page(pg_pt, 0, MEM_PAGE, &mut jobs_pt, &mut mk_pt);
        {
            assert_eq!(jobs_pt.len(), 1, "4 contiguous 16 KiB Gpu parts coalesce into 1 x 64 KiB job");
            assert_eq!(jobs_pt[0].bytes, MEM_PAGE);
            assert_eq!(jobs_pt[0].to_title, 1);
            assert_eq!(coh.counts().jobs_to_title, jobs_before + 1, "jobs_to_title updated");
            assert_eq!(mk_pt.len(), 4, "MEM_R marks emitted for all 4 transitioned parts");
            for p in 0..4 {
                assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Both);
                assert_eq!(coh.right_for(pg_pt, p), MEM_R);
            }

            // A second raw read of the unchanged page gives no job.
            let (mut jobs_pt2, mut mk_pt2) = (Vec::new(), Vec::new());
            coh.export_gpu_raw_page(pg_pt, 0, MEM_PAGE, &mut jobs_pt2, &mut mk_pt2);
            assert!(jobs_pt2.is_empty(), "second raw read emits 0 jobs once transitioned to Both");
            assert!(mk_pt2.is_empty());

            // A GPU write makes the parts Gpu again, and the next raw read exports (1 job).
            let wmk = coh.gpu_wrote_ep(t_pt, 1, 12);
            assert_eq!(wmk.len(), 4);
            for p in 0..4 { assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Gpu); }
            let (mut jobs_pt3, mut mk_pt3) = (Vec::new(), Vec::new());
            coh.export_gpu_raw_page(pg_pt, 0, MEM_PAGE, &mut jobs_pt3, &mut mk_pt3);
            assert_eq!(jobs_pt3.len(), 1, "subsequent GPU write restores Gpu and exports cleanly");
            assert_eq!(jobs_pt3[0].bytes, MEM_PAGE);
            for p in 0..4 { assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Both); }
        }

        coh.assert_invariants();
    }
}

/// After a CPU read of a `Gpu` part a SharedLinear storage stays SharedLinear however many episodes follow; one the CPU
/// never read still flips at `SL_KEEP_ON_WRITE_DEFAULT`.
#[test]
fn sl_cpu_reads_gpu_prevents_demotion() {
    // 1. Read by the CPU: stays SharedLinear for 24 episodes.
    for direct in [true, false] {
        let (mut coh, tid, sid, pages) = sl256(direct);
        assert_eq!(coh.test_sl_cpu_reads_gpu(sid), Some(false));
        let _ = coh.gpu_wrote_ep(tid, 1, 10);
        // The CPU reads a Gpu part on page 0.
        match coh.touch_begin_page_ex(pages[0], 0, false, true, false, SL_VA_A, 4, false, true, false, None, None) {
            TouchBeginResult::Done { .. } if direct => {}
            TouchBeginResult::SharedWait { items, readers: false } if !direct => {
                let _ = host_shared_wait(&mut coh, &items, false);
            }
            other => panic!("unexpected read result (direct={direct}): {other:?}"),
        }
        assert_eq!(coh.test_sl_cpu_reads_gpu(sid), Some(true), "sticky sl_cpu_reads_gpu must be set");

        for cycle in 1..=24u32 {
            let _ = coh.gpu_wrote_ep(tid, 1, 20 + u64::from(cycle));
            let si = ((cycle - 1) as usize) % pages.len();
            let (kind, _w, r, _m) = store_page_until(&mut coh, pages[si], 0, SL_VA_A + (si as u64) * MEM_PAGE, 4096);
            assert_eq!((kind, r), ("done", 1), "cycle {cycle}: must wait readers (I2)");
            assert!(coh.is_shared_linear(tid), "cycle {cycle}: CPU-read surface must NEVER demote to PrivateTwin");
            let _ = sync_now(&mut coh);
        }
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0);
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0);
        assert!(coh.test_sl_pingpong(sid).unwrap().2 >= 24);
        coh.assert_invariants();
    }

    // 2. Never read by the CPU: flips in cycle SL_KEEP_ON_WRITE_DEFAULT.
    {
        let (mut coh, tid, sid, pages) = sl256(true);
        assert_eq!(coh.test_sl_cpu_reads_gpu(sid), Some(false));
        for cycle in 1..=SL_KEEP_ON_WRITE_DEFAULT {
            let _ = coh.gpu_wrote_ep(tid, 1, 100 + u64::from(cycle));
            let si = ((cycle - 1) as usize) % pages.len();
            let (kind, _w, r, _m) = store_page_until(&mut coh, pages[si], 0, SL_VA_A + (si as u64) * MEM_PAGE, 4096);
            assert_eq!((kind, r), ("done", 1));
            if cycle < SL_KEEP_ON_WRITE_DEFAULT {
                assert!(coh.is_shared_linear(tid));
            } else {
                assert!(!coh.is_shared_linear(tid), "never-CPU-read surface still demotes at threshold");
            }
            let _ = sync_now(&mut coh);
        }
        assert_eq!(coh.test_sl_cpu_reads_gpu(sid), Some(false));
        assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 1);
        coh.assert_invariants();
    }
}

/// Raw-read exports become `Both` with `MEM_R` ONLY when the GPU has done them, and only if `write_gen` and part state
/// are unchanged and the storage still exists.
#[test]
fn raw_export_commits_only_on_completion_with_matching_write_gen() {
    let mut coh = Coherence::new();
    let va_pt = 0x7_7200_0000u64;
    let va_sl = 0x7_7201_0000u64;
    let pg_pt = 970u32;
    let pg_sl = 971u32;

    let (t_pt, s_pt, _) = ro_add(&mut coh, va_pt, MEM_PAGE, 1601, true, &[pg_pt], false);
    let _ = sync_now(&mut coh);
    let _ = coh.gpu_wrote_ep(t_pt, 1, 50);
    for p in 0..4 {
        assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Gpu);
        assert_eq!(coh.right_for(pg_pt, p), 0);
    }

    // A SharedLinear storage is left out by both calls.
    let (t_sl, _s_sl, _) = ro_add(&mut coh, va_sl, MEM_PAGE, 1602, true, &[pg_sl], true);
    let _ = sync_now(&mut coh);
    let _ = coh.gpu_wrote_ep(t_sl, 1, 51);
    let mut sl_jobs = Vec::new();
    let mut sl_snap = Vec::new();
    coh.export_gpu_raw_page_peek(pg_sl, 0, MEM_PAGE, &mut sl_jobs);
    coh.snapshot_gpu_raw_page(pg_sl, 0, MEM_PAGE, &mut sl_snap);
    assert!(sl_jobs.is_empty() && sl_snap.is_empty(), "SharedLinear skipped");

    // 1. When queued: 1 joined job, 4 parts listed, and the parts STAY Gpu.
    let mut jobs = Vec::new();
    let mut snap = Vec::new();
    coh.export_gpu_raw_page_peek(pg_pt, 0, MEM_PAGE, &mut jobs);
    coh.snapshot_gpu_raw_page(pg_pt, 0, MEM_PAGE, &mut snap);
    assert_eq!(jobs.len(), 1, "4 contiguous parts still coalesce into 1 job");
    assert_eq!(snap.len(), 4);
    for p in 0..4 {
        assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Gpu, "must stay Gpu before GPU completion");
        assert_eq!(coh.right_for(pg_pt, p), 0, "MEM_R must NOT be granted before GPU completion");
    }

    // 2. Done with write_gen unchanged: Gpu -> Both with MEM_R marks.
    let mut mk = Vec::new();
    let committed = coh.commit_gpu_raw_items(&snap, &mut mk);
    assert_eq!(committed, 4);
    assert_eq!(mk.len(), 4);
    for p in 0..4 {
        assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Both);
        assert_eq!(coh.right_for(pg_pt, p), MEM_R);
    }

    // 3. ANOTHER GPU write while the export is in flight: not committed.
    let _ = coh.gpu_wrote_ep(t_pt, 1, 52);
    let mut snap2 = Vec::new();
    coh.snapshot_gpu_raw_page(pg_pt, 0, MEM_PAGE, &mut snap2);
    assert_eq!(snap2.len(), 4);
    let _ = coh.gpu_wrote_ep(t_pt, 1, 53); // moves write_gen
    let mut mk2 = Vec::new();
    let committed2 = coh.commit_gpu_raw_items(&snap2, &mut mk2);
    assert_eq!(committed2, 0, "write_gen changed mid-flight: must NOT commit Both");
    assert!(mk2.is_empty());
    for p in 0..4 {
        assert_eq!(coh.test_slot_part(s_pt, 0, p).unwrap().0, PartState::Gpu);
        assert_eq!(coh.right_for(pg_pt, p), 0);
    }

    // 4. Storage removed in flight: nothing happens.
    let mut snap3 = Vec::new();
    coh.snapshot_gpu_raw_page(pg_pt, 0, MEM_PAGE, &mut snap3);
    assert_eq!(snap3.len(), 4);
    let _ = coh.remove(t_pt, 60);
    let mut mk3 = Vec::new();
    assert_eq!(coh.commit_gpu_raw_items(&snap3, &mut mk3), 0);
    assert!(mk3.is_empty());
    coh.assert_invariants();
}

/// A CPU store by hand beside a disjoint `Gpu` PrivateTwin `B` in the same 16 KiB part (`SL_NBR_PT_WRITE_SKIPPED`):
/// 1. `A` a `Both` PrivateTwin: repeated stores never read `B` back; `A` goes `Cpu` with a snapshot that covers all of them.
/// 2. `A` SharedLinear: waits for `A` where needed; `B` is never exported.
/// 3. A store over `B`'s bytes, an unknown range, `allow_by_hand == false` or a missing snapshot source still export `B`.
/// Planted fault `neg_sl` 131072 leaves `A` wrongly `Both`.
#[test]
fn write_disjoint_pt_neighbor_skips_readback() {
    // Case 1: Both PrivateTwin A ([32 KiB, 40 KiB)) + disjoint Gpu PrivateTwin B ([44 KiB, 64 KiB)) in part 2.
    {
        let mut coh = Coherence::new();
        let (tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], false)
            .expect("add B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);

        let _ = sync_now(&mut coh);
        assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Both, PartState::Both));

        let mut mem_part = Box::new([0x11u8; 16384]);
        for frame in 0..5u8 {
            // The GPU writes B every frame.
            let _ = coh.gpu_wrote_ep(tid_b, 1, 100 + u64::from(frame));
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
            assert_eq!(coh.right_for(PA0, 2), 0);

            // The frame's 1st CPU write to A: by hand, no readback.
            let r1 = coh.touch_begin_page_ex(
                PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 64, 16, true, true, false, Some(&mem_part), None,
            );
            assert!(matches!(r1, TouchBeginResult::ByHand), "frame {frame} write #1: {r1:?}");
            assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu, "A transitioned Both -> Cpu");
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu, "B stayed Gpu, unexported");
            assert_eq!(coh.right_for(PA0, 2), 0, "part 2 stays protected");
            // Write 1 lands in guest memory.
            mem_part[64..80].fill(0x20 + frame);

            // 2nd and 3rd write to A while B is still Gpu: by hand, the snapshot stays.
            for extra in 0..2u64 {
                let off = 128 + extra * 32;
                let rk = coh.touch_begin_page_ex(
                    PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + off, 16, true, true, false, Some(&mem_part), None,
                );
                assert!(matches!(rk, TouchBeginResult::ByHand), "frame {frame} extra write {extra}: {rk:?}");
                assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu);
                assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
                mem_part[off as usize..(off as usize + 16)].fill(0x40 + frame);
            }

            // The sync uploads A's diff against the snapshot from before write 1: both [64..80) and [128..176).
            let (mut ch, mut mk) = (Vec::new(), Vec::new());
            let stamp = coh.sync_begin(&mut ch, &mut mk);
            assert!(ch.iter().any(|c| c.stor_id == sid_a && (c.merges & (1 << 2)) != 0), "A settled with merge snapshot");
            assert!(!ch.iter().any(|c| c.stor_id == sid_b), "B untouched");
            let mut mk2 = Vec::new();
            coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
            let diffs = coh.diff_merge(sid_a, 0, 2, &mem_part, true);
            assert!(!diffs.is_empty(), "diff_merge captured CPU writes to A");
            let covers_w1 = diffs.iter().any(|&(lo, hi)| lo <= 32768 + 64 && hi >= 32768 + 80);
            let covers_w2 = diffs.iter().any(|&(lo, hi)| lo <= 32768 + 128 && hi >= 32768 + 144);
            let covers_w3 = diffs.iter().any(|&(lo, hi)| lo <= 32768 + 160 && hi >= 32768 + 176);
            assert!(covers_w1 && covers_w2 && covers_w3, "diff_merge must cover all repeated writes in frame {frame}: {diffs:?}");
            coh.handed_done();
            assert_eq!(part_state(&coh, sid_a, 2), PartState::Both);
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
        }
        assert_eq!(coh.sl_stats()[SL_NBR_PT_WRITE_SKIPPED], 5);

        // A write over B's bytes still reads B back.
        let r_ov = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 44 * 1024 + 8, 8, true, true, false, Some(&mem_part), None,
        );
        match r_ov {
            TouchBeginResult::Readback { items } => {
                assert_eq!(items.len(), 1);
                assert_eq!(items[0].stor_id, sid_b);
                coh.touch_readback_done_parts(1, &quads(&items));
            }
            other => panic!("overlapping write to B must trigger Readback, got {other:?}"),
        }

        // `needs_snap` with `part_bytes = None`: a readback, never a lost snapshot.
        let _ = coh.gpu_wrote_ep(tid_b, 1, 200);
        let r_nosnap = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 64, 16, true, true, false, None, None,
        );
        match r_nosnap {
            TouchBeginResult::Readback { items } => {
                assert_eq!(items.len(), 1);
                assert_eq!(items[0].stor_id, sid_b);
                coh.touch_readback_done_parts(1, &quads(&items));
            }
            other => panic!("missing part_bytes for writable Both PT must fall back safely, got {other:?}"),
        }

        // Unknown range and `allow_by_hand = false`: a readback.
        for (fbytes, allow_bh) in [(0u32, true), (16u32, false)] {
            let _ = coh.gpu_wrote_ep(tid_b, 1, 210 + u64::from(fbytes));
            let r = coh.touch_begin_page_ex(
                PA0, 2, true, true, allow_bh, SL_VA_A + 2 * PART_BYTES + 64, fbytes, allow_bh, true, false, Some(&mem_part), None,
            );
            match r {
                TouchBeginResult::Readback { items } => {
                    assert_eq!(items[0].stor_id, sid_b);
                    coh.touch_readback_done_parts(1, &quads(&items));
                }
                other => panic!("(fbytes={fbytes}, allow_bh={allow_bh}) must fall back to Readback, got {other:?}"),
            }
        }
        let _ = tid_a;
        coh.assert_invariants();
    }

    // Case 2: SharedLinear A + disjoint Gpu PrivateTwin B in part 2, with `sl_cpu_reads_gpu` set.
    {
        let (mut coh, tid_a, sid_a, tid_b, sid_b) = sl40_with_pt_neighbor_mode(true);
        // The GPU writes A, the CPU reads A: sets the flag.
        let _ = coh.gpu_wrote_ep(tid_a, 1, 10);
        let _ = coh.gpu_wrote_ep(tid_b, 1, 11);
        let (rkind, _, rexported) = read_until(&mut coh, SL_VA_A + 2 * PART_BYTES + 16, 8, true);
        assert_eq!(rkind, "byhand");
        assert!(rexported.is_empty(), "read of SL A beside Gpu PT B: 0 readbacks");

        let pb = Box::new([0u8; 16384]);
        for iter in 0..(SL_KEEP_ON_WRITE_DEFAULT + 4) {
            let _ = coh.gpu_wrote_ep(tid_a, 1, 20 + u64::from(iter));
            let _ = coh.gpu_wrote_ep(tid_b, 1, 30 + u64::from(iter));
            // A write to A waits for A's producer, then for its readers, then is done by hand. B is not read back.
            let mut waits = 0u32;
            let mut readbacks = 0u32;
            let mut res = "";
            for step in 0..8 {
                match coh.touch_begin_page_ex(
                    PA0, 2, true, step == 0, true, SL_VA_A + 2 * PART_BYTES + 32, 8, true, true, false, Some(&pb), None,
                ) {
                    TouchBeginResult::ByHand => { res = "byhand"; break; }
                    TouchBeginResult::SharedWait { items, readers } => {
                        assert!(items.iter().all(|it| it.stor_id == sid_a), "only SL A waited");
                        waits += 1;
                        let _ = host_shared_wait(&mut coh, &items, readers);
                    }
                    TouchBeginResult::Readback { items } => {
                        readbacks += 1;
                        coh.touch_readback_done_parts(1, &quads(&items));
                    }
                    other => panic!("unexpected {other:?}"),
                }
            }
            assert_eq!(res, "byhand");
            assert_eq!(readbacks, 0, "iter {iter}: 0 readbacks of disjoint Gpu PrivateTwin B");
            assert!(waits >= 1, "iter {iter}: A's SharedWait ran cleanly");
            assert!(coh.is_shared_linear(tid_a), "Wave N1 sticky sl_cpu_reads_gpu preserved across writes");
            assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu);
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);

            // 2nd write to A in the same frame: by hand at once.
            let r2 = coh.touch_begin_page_ex(
                PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 48, 8, true, true, false, Some(&pb), None,
            );
            assert!(matches!(r2, TouchBeginResult::ByHand));
            let _ = sync_now(&mut coh);
            assert_eq!(part_state(&coh, sid_a, 2), PartState::Both);
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
        }
        assert_eq!(coh.sl_stats()[SL_NBR_PT_WRITE_SKIPPED], u64::from(SL_KEEP_ON_WRITE_DEFAULT + 4));
        coh.assert_invariants();
    }

    // Case 3: reads, without any SharedLinear holder in the part.
    {
        let mut coh = Coherence::new();
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], false)
            .expect("add B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);
        let _ = sync_now(&mut coh);
        let _ = coh.gpu_wrote_ep(tid_b, 1, 50);
        // On a retry (`first_iter = false`) a read of A's bytes still doesn't export B.
        let r = coh.touch_begin_page_ex(
            PA0, 2, false, false, true, SL_VA_A + 2 * PART_BYTES + 16, 8, true, true, false, None, None,
        );
        assert!(matches!(r, TouchBeginResult::ByHand), "generalized read bypass: {r:?}");
        assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
        assert_eq!(coh.sl_stats()[SL_NBR_PT_READ_SKIPPED], 1);
        coh.assert_invariants();
    }

    // Case 4: planted fault `neg_sl` 131072.
    {
        let mut coh = Coherence::new();
        coh.neg_sl = 131072;
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], false)
            .expect("add B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);
        let _ = sync_now(&mut coh);
        let _ = coh.gpu_wrote_ep(tid_b, 1, 55);
        let pb = Box::new([0u8; 16384]);
        let r = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 16, 8, true, true, false, Some(&pb), None,
        );
        assert!(matches!(r, TouchBeginResult::ByHand));
        assert_eq!(part_state(&coh, sid_a, 2), PartState::Both, "mutant skips transitioning A -> Cpu");
    }

    // Case 5: Both A ([32 KiB, 48 KiB)) and Gpu B ([40 KiB, 48 KiB)) share bytes. A CPU write to A's own prefix must
    // export B first, or A's upload would read old guest bytes. With STALE_STORE off; with it on only the stored bytes
    // go up (`stale_alias_store_does_not_wait`).
    {
        let mut coh = Coherence::new();
        coh.set_stale_store(false);
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 48 * 1024, 256), Some(Box::new(tex_all(48 * 1024, 256))), H_A, 0, false, &[PA0], false)
            .expect("add aliased A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 40 * 1024, 24 * 1024, 256), Some(Box::new(tex_all(24 * 1024, 256))), H_N, 0, true, &[PA0], false)
            .expect("add aliased B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);
        let _ = sync_now(&mut coh);
        let _ = coh.gpu_wrote_ep(tid_b, 1, 60);
        let pb = Box::new([0u8; 16384]);
        let r = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 16, 16, true, true, false, Some(&pb), None,
        );
        match r {
            TouchBeginResult::Readback { items } => {
                assert_eq!(items.len(), 1);
                assert_eq!(items[0].stor_id, sid_b, "aliased Gpu B MUST be exported before A transitions to Cpu");
                coh.touch_readback_done_parts(1, &quads(&items));
            }
            other => panic!("aliased Both A + Gpu B must trigger Readback, got {other:?}"),
        }
        assert_eq!(coh.sl_stats()[SL_NBR_PT_WRITE_SKIPPED], 0);
        coh.assert_invariants();
    }
}

/// A `Both` PrivateTwin `A` beside a disjoint SharedLinear `B`, without a `Gpu` PrivateTwin in the part:
/// 1. `B` `Gpu`: CPU writes to `A` by hand need no wait, `B` stays `Gpu` and write-protected, and `A` goes `Cpu` with a snapshot.
/// 2. `B` `Both`, readers not waited for: the same, and a later write to `B`'s own bytes still waits for its readers.
/// 3. A read of `A` by hand without direct reads: no wait either.
#[test]
fn write_disjoint_shared_linear_skips_wait() {
    // Case 1: A ([32 KiB, 40 KiB)) + disjoint Gpu SharedLinear B ([44 KiB, 64 KiB)).
    for direct in [true, false] {
        let mut coh = Coherence::new();
        assert!(coh.set_sl_direct_read(direct));
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);

        let _ = sync_now(&mut coh);
        assert!(coh.is_shared_linear(tid_b));
        assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Both, PartState::Both));

        let mut mem_part = Box::new([0x33u8; 16384]);
        for frame in 0..5u8 {
            // The GPU writes B every frame; no Gpu PrivateTwin is in part 2.
            let _ = coh.gpu_wrote_ep(tid_b, 1, 100 + u64::from(frame));
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
            assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0);

            // Write 1 to A: by hand, no wait, A -> Cpu with a snapshot, B stays Gpu.
            let r1 = coh.touch_begin_page_ex(
                PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 64, 16, true, true, false, Some(&mem_part), None,
            );
            assert!(matches!(r1, TouchBeginResult::ByHand), "direct={direct} frame {frame} w1: {r1:?}");
            assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu, "A transitioned Both -> Cpu");
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu, "disjoint SL B stayed Gpu");
            assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0, "MEM_W NOT lifted on part 2 (O2 preserved)");
            mem_part[64..80].fill(0x50 + frame);

            // Write 2 to A in the same frame: by hand, the snapshot stays.
            let r2 = coh.touch_begin_page_ex(
                PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 128, 16, true, true, false, Some(&mem_part), None,
            );
            assert!(matches!(r2, TouchBeginResult::ByHand), "direct={direct} frame {frame} w2: {r2:?}");
            mem_part[128..144].fill(0x60 + frame);

            // The sync uploads A's diff with both writes; B is untouched.
            let (mut ch, mut mk) = (Vec::new(), Vec::new());
            let stamp = coh.sync_begin(&mut ch, &mut mk);
            assert!(ch.iter().any(|c| c.stor_id == sid_a && (c.merges & (1 << 2)) != 0), "A settled with merge snapshot");
            assert!(!ch.iter().any(|c| c.stor_id == sid_b), "B untouched by sync");
            let mut mk2 = Vec::new();
            coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
            let diffs = coh.diff_merge(sid_a, 0, 2, &mem_part, true);
            assert!(diffs.iter().any(|&(lo, hi)| lo <= 32768 + 64 && hi >= 32768 + 80), "diff_merge covers w1: {diffs:?}");
            assert!(diffs.iter().any(|&(lo, hi)| lo <= 32768 + 128 && hi >= 32768 + 144), "diff_merge covers w2: {diffs:?}");
            coh.handed_done();
            assert_eq!(part_state(&coh, sid_a, 2), PartState::Both);
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
            assert!(coh.is_shared_linear(tid_b));
        }
        assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], 0, "direct={direct}: 0 SharedWaits across all frames");
        assert_eq!(coh.sl_stats()[SL_EXPORTS_SKIPPED], 0, "direct={direct}: 0 SL Gpu publishes");
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0, "direct={direct}: disjoint SL B never demoted");
        assert_eq!(coh.sl_stats()[SL_NBR_PT_WRITE_SKIPPED], 5);

        // Case 3: a read by hand without direct reads.
        if !direct {
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
            let rr = coh.touch_begin_page_ex(
                PA0, 2, false, false, true, SL_VA_A + 2 * PART_BYTES + 16, 8, true, true, false, None, None,
            );
            assert!(matches!(rr, TouchBeginResult::ByHand), "read beside disjoint Gpu SL must return ByHand: {rr:?}");
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu, "B stays Gpu");
            assert_eq!(coh.sl_stats()[SL_WAIT_READ], 0);
            assert_eq!(coh.sl_stats()[SL_NBR_PT_READ_SKIPPED], 1);
        }
        coh.assert_invariants();
    }

    // Case 2: A + disjoint Both SharedLinear B whose readers were not waited for.
    {
        let mut coh = Coherence::new();
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);

        let _ = sync_now(&mut coh);
        assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Both, PartState::Both));

        let mut mem_part = Box::new([0x44u8; 16384]);
        let r = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 32, 16, true, true, false, Some(&mem_part), None,
        );
        assert!(matches!(r, TouchBeginResult::ByHand), "write to A beside Both (!wr_ok) SL B: {r:?}");
        assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu, "A transitioned Both -> Cpu");
        assert_eq!(part_state(&coh, sid_b, 2), PartState::Both, "B stayed Both & protected");
        assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0, "MEM_W NOT lifted (O2 preserved)");
        assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], 0);
        mem_part[32..48].fill(0x77);

        // A's snapshot has the write.
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let stamp = coh.sync_begin(&mut ch, &mut mk);
        assert!(ch.iter().any(|c| c.stor_id == sid_a && (c.merges & (1 << 2)) != 0));
        let mut mk2 = Vec::new();
        coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
        let diffs = coh.diff_merge(sid_a, 0, 2, &mem_part, true);
        assert!(diffs.iter().any(|&(lo, hi)| lo <= 32768 + 32 && hi >= 32768 + 48), "diff_merge covers A write: {diffs:?}");
        coh.handed_done();

        // A later write to B's own bytes must still wait for B's readers.
        let r_own = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 44 * 1024 + 16, 8, true, true, false, Some(&mem_part), None,
        );
        match r_own {
            TouchBeginResult::SharedWait { items, readers: true } => {
                assert_eq!(items.len(), 1);
                assert_eq!(items[0].stor_id, sid_b);
                let _ = host_shared_wait(&mut coh, &items, true);
            }
            other => panic!("own-bytes write to B must still SharedWait readers (O2): {other:?}"),
        }
        assert!(coh.is_shared_linear(tid_b));
        coh.assert_invariants();
    }
}

/// PrivateTwin `A` ([32 KiB, 48 KiB)) and `Gpu` SharedLinear `B` ([40 KiB, 64 KiB)) share bytes: a CPU write to `A`'s own
/// prefix must wait for `B` BEFORE `A`'s snapshot is taken, so that `B`'s writes are in guest memory. The retry is then
/// done by hand and `B` stays protected.
#[test]
fn aliased_both_pt_and_gpu_sl_waits_before_snapshot() {
    // Case 1: A `Stale`, as `gpu_wrote_ep(tid_b)` leaves it. STALE_STORE off: with it on nothing waits here
    // (`stale_alias_store_does_not_wait`).
    {
        let mut coh = Coherence::new();
        coh.set_stale_store(false);
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 48 * 1024, 256), Some(Box::new(tex_all(48 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add aliased PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 40 * 1024, 24 * 1024, 256), Some(Box::new(tex_all(24 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add aliased SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);

        let _ = sync_now(&mut coh);
        let _ = coh.gpu_wrote_ep(tid_b, 1, 80);
        assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Stale, PartState::Gpu));

        let pb_before = Box::new([0x11u8; 16384]);
        // A write to A's prefix [32 KiB + 16, 32 KiB + 32) waits for B first.
        let r1 = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 16, 16, true, true, false, Some(&pb_before), None,
        );
        match r1 {
            TouchBeginResult::SharedWait { items, readers: false } => {
                assert_eq!(items.len(), 1);
                assert_eq!(items[0].stor_id, sid_b, "aliased Gpu SL B MUST be waited before A transitions");
                assert_eq!(part_state(&coh, sid_a, 2), PartState::Stale, "A not transitioned yet");
                let _ = host_shared_wait(&mut coh, &items, false);
            }
            other => panic!("aliased Stale A + Gpu SL B must trigger SharedWait, got {other:?}"),
        }
        assert_eq!(part_state(&coh, sid_b, 2), PartState::Both, "B published by SharedWait");

        // Retry: B is Both now, so A can change by hand.
        let pb_after = Box::new([0x22u8; 16384]);
        let r2 = coh.touch_begin_page_ex(
            PA0, 2, true, false, true, SL_VA_A + 2 * PART_BYTES + 16, 16, true, true, false, Some(&pb_after), None,
        );
        assert!(matches!(r2, TouchBeginResult::ByHand), "retry after B published completes ByHand: {r2:?}");
        assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu);
        assert_eq!(part_state(&coh, sid_b, 2), PartState::Both);
        assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0, "B stays write-protected (O2)");
        assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], 1);
        coh.assert_invariants();
    }

    // Case 2: A `Both`, B `Gpu`: the wait for B must come BEFORE A's snapshot.
    {
        let mut coh = Coherence::new();
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 48 * 1024, 256), Some(Box::new(tex_all(48 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add aliased PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 40 * 1024, 24 * 1024, 256), Some(Box::new(tex_all(24 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add aliased SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);

        let _ = sync_now(&mut coh);
        // Set B to Gpu and A back to Both.
        let _ = coh.gpu_wrote_ep(tid_b, 1, 90);
        coh.set_part_state_why(sid_a, 0, 2, PartState::Both, 0);
        assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Both, PartState::Gpu));

        let pb_stale = Box::new([0xAAu8; 16384]);
        let r1 = coh.touch_begin_page_ex(
            PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 16, 16, true, true, false, Some(&pb_stale), None,
        );
        match r1 {
            TouchBeginResult::SharedWait { items, readers: false } => {
                assert_eq!(items.len(), 1);
                assert_eq!(items[0].stor_id, sid_b, "aliased Both A MUST wait Gpu SL B before snapshotting A");
                assert_eq!(part_state(&coh, sid_a, 2), PartState::Both, "A must stay Both (no stale snapshot taken)");
                let _ = host_shared_wait(&mut coh, &items, false);
            }
            other => panic!("aliased Both A + Gpu SL B must trigger SharedWait before snapshotting A, got {other:?}"),
        }
        assert_eq!(part_state(&coh, sid_b, 2), PartState::Both);

        // Retry with guest memory that has B's GPU write (0xBB), then the CPU store lands (0xCC).
        let mut pb_fresh = Box::new([0xBBu8; 16384]);
        let r2 = coh.touch_begin_page_ex(
            PA0, 2, true, false, true, SL_VA_A + 2 * PART_BYTES + 16, 16, true, true, false, Some(&pb_fresh), None,
        );
        assert!(matches!(r2, TouchBeginResult::ByHand), "retry after B waited snapshots A and returns ByHand: {r2:?}");
        assert_eq!(part_state(&coh, sid_a, 2), PartState::Cpu);
        assert_eq!(part_state(&coh, sid_b, 2), PartState::Both);
        pb_fresh[16..32].fill(0xCC);
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let stamp = coh.sync_begin(&mut ch, &mut mk);
        assert!(ch.iter().any(|c| c.stor_id == sid_a && (c.merges & (1 << 2)) != 0));
        let mut mk2 = Vec::new();
        coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
        let diffs = coh.diff_merge(sid_a, 0, 2, &pb_fresh, true);
        // Only [16..32) differs from the snapshot taken after the wait, not the bytes shared with B.
        assert!(diffs.iter().any(|&(lo, hi)| lo <= 32768 + 16 && hi >= 32768 + 32), "diff_merge covers CPU write: {diffs:?}");
        assert!(diffs.iter().all(|&(_, hi)| hi <= 32768 + 4096), "snapshot taken AFTER B's GPU write: {diffs:?}");
        coh.handed_done();
        assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], 1);
        coh.assert_invariants();
    }
}

/// Writes that can't be done by hand beside a disjoint SharedLinear `B` flip `B` to PrivateTwin within `sl_keep_on_write`
/// episodes, so the waits end. With `sl_cpu_reads_gpu` set `B` is never flipped.
#[test]
fn non_byhand_neighbor_write_demotes_sl() {
    let run_non_byhand_store = |coh: &mut Coherence, fva: u64| -> (u32, u32) {
        let pb = Box::new([0x55u8; 16384]);
        let (mut waits, mut rwaits) = (0u32, 0u32);
        for k in 0..8 {
            match coh.touch_begin_page_ex(PA0, 2, true, k == 0, false, fva, 16, false, true, false, Some(&pb), None) {
                TouchBeginResult::Done { .. } => return (waits, rwaits),
                TouchBeginResult::SharedWait { items, readers } => {
                    waits += 1;
                    rwaits += u32::from(readers);
                    let mut rev = Vec::new();
                    let _ = coh.sl_take_revokes(&mut rev);
                    let _ = host_shared_wait(coh, &items, readers);
                }
                TouchBeginResult::Readback { items } => {
                    coh.touch_readback_done_parts(1, &quads(&items));
                }
                other => panic!("unexpected non-by-hand store result: {other:?}"),
            }
        }
        panic!("non-by-hand store never resolved");
    };

    // Case 1: Gpu SharedLinear B flips in episode SL_KEEP_ON_WRITE_DEFAULT, with and without direct reads.
    for direct in [true, false] {
        let mut coh = Coherence::new();
        assert!(coh.set_sl_direct_read(direct));
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);
        let _ = sync_now(&mut coh);
        assert!(coh.is_shared_linear(tid_b));

        for ep in 1..=SL_KEEP_ON_WRITE_DEFAULT {
            let _ = coh.gpu_wrote_ep(tid_b, 1, 200 + u64::from(ep));
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Gpu);
            let (w, rw) = run_non_byhand_store(&mut coh, SL_VA_A + 2 * PART_BYTES + 64);
            assert_eq!((w, rw), (2, 1), "direct={direct} ep {ep}: writer wait then readers wait");
            if ep < SL_KEEP_ON_WRITE_DEFAULT {
                assert!(coh.is_shared_linear(tid_b), "direct={direct} ep {ep}: kept SharedLinear");
                assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0);
            } else {
                assert!(!coh.is_shared_linear(tid_b), "direct={direct} ep {ep}: demoted to PrivateTwin");
                assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 1);
                assert_eq!(coh.sl_stats()[SL_CPU_WRITE_TO_PRIVATE], 0, "neighbour demotion does not inflate own-bytes counter");
                if direct {
                    // Part 3 of B was still Gpu when B flipped: it must have lost MEM_R.
                    assert_eq!(coh.right_for(PA0, 3), 0, "other Gpu part of flipped B loses direct MEM_R");
                    assert!(coh.sl_stats()[SL_FLIP_REVOKES] >= 1);
                }
            }
            let _ = sync_now(&mut coh);
        }
        // Later writes of that kind wait for nothing.
        let waits_before = coh.sl_stats()[SL_WAIT_WRITE];
        let (w_after, rw_after) = run_non_byhand_store(&mut coh, SL_VA_A + 2 * PART_BYTES + 64);
        assert_eq!((w_after, rw_after), (0, 0), "stalls terminated after demotion");
        assert_eq!(coh.sl_stats()[SL_WAIT_WRITE], waits_before);
        coh.assert_invariants();
    }

    // Case 2: Both SharedLinear B, never written by the GPU, flips within SL_KEEP_ON_WRITE_DEFAULT episodes.
    {
        let mut coh = Coherence::new();
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);
        let _ = sync_now(&mut coh);

        let mut demoted_at = 0u32;
        for ep in 1..=SL_KEEP_ON_WRITE_DEFAULT {
            assert_eq!(part_state(&coh, sid_b, 2), PartState::Both);
            let (w, rw) = run_non_byhand_store(&mut coh, SL_VA_A + 2 * PART_BYTES + 64);
            assert_eq!((w, rw), (1, 1), "ep {ep}: one readers wait");
            if !coh.is_shared_linear(tid_b) && demoted_at == 0 {
                demoted_at = ep;
            }
            let _ = sync_now(&mut coh);
        }
        assert!(demoted_at > 0 && demoted_at <= SL_KEEP_ON_WRITE_DEFAULT, "demoted at ep {demoted_at}");
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 1);
        // No waits after the flip.
        let (w_after, rw_after) = run_non_byhand_store(&mut coh, SL_VA_A + 2 * PART_BYTES + 64);
        assert_eq!((w_after, rw_after), (0, 0));
        coh.assert_invariants();
    }

    // Case 3: with `sl_cpu_reads_gpu` B is not flipped.
    {
        let mut coh = Coherence::new();
        let (_tid_a, sid_a, _) = coh
            .add_ex(layout(SL_VA_A, 40 * 1024, 256), Some(Box::new(tex_all(40 * 1024, 256))), H_A, 0, true, &[PA0], false)
            .expect("add PT A");
        let _ = coh.current_begin(sid_a, false);
        let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
        coh.unpin_stor(sid_a);

        let (tid_b, sid_b, _) = coh
            .add_ex(layout(SL_VA_A + 44 * 1024, 20 * 1024, 256), Some(Box::new(tex_all(20 * 1024, 256))), H_N, 0, true, &[PA0], true)
            .expect("add SL B");
        let _ = coh.current_begin(sid_b, false);
        let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
        coh.unpin_stor(sid_b);
        let _ = sync_now(&mut coh);

        // A CPU read of B's Gpu part sets the flag.
        let _ = coh.gpu_wrote_ep(tid_b, 1, 300);
        let _ = coh.touch_begin_page_ex(PA0, 2, false, true, false, SL_VA_A + 44 * 1024 + 16, 4, false, true, false, None, None);
        assert_eq!(coh.test_sl_cpu_reads_gpu(sid_b), Some(true));

        for ep in 1..=(SL_KEEP_ON_WRITE_DEFAULT + 4) {
            let _ = coh.gpu_wrote_ep(tid_b, 1, 300 + u64::from(ep));
            let _ = run_non_byhand_store(&mut coh, SL_VA_A + 2 * PART_BYTES + 64);
            assert!(coh.is_shared_linear(tid_b), "ep {ep}: CPU-readback SL B must NOT be demoted by neighbour writes");
            let _ = sync_now(&mut coh);
        }
        assert_eq!(coh.sl_stats()[SL_TO_PRIVATE], 0);
        coh.assert_invariants();
    }
}

/// A texture of 7 mips on 8 pages (512 KiB) in the console's order:
/// slot 0: mips 3..6 (tail); slot 1: mip 2; slots 2..3: mip 1; slots 4..7: mip 0.
fn layout_of_7_mips_and_tex_all(va: u64) -> (CohLayout, Box<CohTexAll>) {
    let total = 8 * MEM_PAGE;
    let mut ta = CohTexAll {
        plane: [CohTexPlane {
            at: 0, slab: total, bytes: total,
            eq: 255, e: 4, log2: 16, bw: 0, bh: 0, bd: 0, block: 1, tail: 3, levels: 7, slabs: 1,
            level: [CohTexLevel { base: 0, bytes: 0, pitch: 0, tx: 0, ty: 0, w: 0, h: 0, d: 1, row: 0, in_tail: 0, tail_bytes: 0 }; 15],
        }; 2],
        planes: 1, mode: 0, d3: 0, nmeta: 0, bytes: total, align: MEM_PAGE,
        meta_at: [0; 2], meta_bytes: [0; 2],
    };
    ta.plane[0].level[0] = CohTexLevel { base: 4 * MEM_PAGE, bytes: 4 * MEM_PAGE, pitch: 16, tx: 0, ty: 0, w: 256, h: 256, d: 1, row: 0, in_tail: 0, tail_bytes: 0 };
    ta.plane[0].level[1] = CohTexLevel { base: 2 * MEM_PAGE, bytes: 2 * MEM_PAGE, pitch: 8,  tx: 0, ty: 0, w: 128, h: 128, d: 1, row: 0, in_tail: 0, tail_bytes: 0 };
    ta.plane[0].level[2] = CohTexLevel { base: 1 * MEM_PAGE, bytes: 1 * MEM_PAGE, pitch: 4,  tx: 0, ty: 0, w: 64,  h: 64,  d: 1, row: 0, in_tail: 0, tail_bytes: 0 };
    for k in 3..7usize {
        let dim = 64u32 >> (k - 2);
        ta.plane[0].level[k] = CohTexLevel { base: 0, bytes: MEM_PAGE, pitch: 1, tx: 0, ty: 0, w: dim, h: dim, d: 1, row: 0, in_tail: 0, tail_bytes: 0 };
    }
    let lay = CohLayout {
        va, bytes: total, plane_at: [0, 0], plane_bytes: [total, 0],
        meta_at: [0, 0], meta_bytes: [0, 0], mode: 0, dim: 2, width: 256, height: 256,
        depth: 1, levels: 7, slices: 1, format: 87, planes: 1, nmeta: 0, family: 0,
        plane0_e: 4, plane0_block: 1,
    };
    (lay, Box::new(ta))
}

/// `sync_one_mips` settles the mips asked for even after a wider view.
#[test]
fn narrow_view_settles_only_its_mips() {
    let mut coh = Coherence::new();
    let va = 0x7_9600_0000u64;
    let (lay, ta) = layout_of_7_mips_and_tex_all(va);
    // Slot 0: mask 0x78; slot 1: 0x04; slots 2..=3: 0x02; slots 4..=7: 0x01.
    let (tid, sid, _) = coh
        .add_ex(lay, Some(ta), 3301, 0, false, &[900, 901, 902, 903, 904, 905, 906, 907], false)
        .unwrap();
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Cpu, &[]);
    coh.unpin_stor(sid);

    // 1. A narrow SRV: mips 3..6.
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_one_mips(tid, 0x78, &mut ch, &mut mk);
    let settled1: Vec<u32> = ch.iter().map(|c| c.slot_idx).collect();
    assert_eq!(settled1, vec![0], "initial narrow SRV settles mips 3..6 only");

    // 2. A copy settles all mapped CPU slots.
    ch.clear();
    mk.clear();
    let _ = coh.sync_one_mips(tid, u32::MAX, &mut ch, &mut mk);
    assert_eq!(ch.len(), 7, "sync_one settles remaining mapped Cpu slots 1..7");

    // 3. Slot 4 (mip 0) becomes `Cpu` again: a view of mips 3..6 must not settle it, only one of mip 0.
    let _ = coh.invalidate_raw_write_page_ep(904, 0, 16384, 1);
    assert_eq!(coh.test_slot_part(sid, 4, 0).unwrap().0, PartState::Cpu);

    ch.clear();
    mk.clear();
    let _ = coh.sync_one_mips(tid, 0x78, &mut ch, &mut mk);
    let settled_narrow: Vec<u32> = ch.iter().map(|c| c.slot_idx).collect();
    assert!(settled_narrow.is_empty(), "narrow SRV 0x78 must not re-widen into mip 0");
    assert_eq!(coh.test_slot_part(sid, 4, 0).unwrap().0, PartState::Cpu);

    // 4. A view of mip 0 settles slot 4.
    ch.clear();
    mk.clear();
    let _ = coh.sync_one_mips(tid, 0x01, &mut ch, &mut mk);
    let settled_wide: Vec<u32> = ch.iter().map(|c| c.slot_idx).collect();
    assert_eq!(settled_wide, vec![4], "explicit mip 0 SRV settles slot 4 on demand");
    assert_eq!(coh.test_slot_part(sid, 4, 0).unwrap().0, PartState::Both);
    coh.assert_invariants();
}

/// A granted (not by-hand) CPU store into PrivateTwin part `part` of `pt64()` at byte `off`: Both -> Cpu with the
/// pre-store guest bytes (`zeros`) as the part's snapshot.
fn cpu_store_bytes(coh: &mut Coherence, sid: StorId, part: usize, off: u64, snap: Option<&[u8; 16384]>) {
    let fva = SL_VA_B + (part as u64) * PART_BYTES + off;
    match coh.touch_begin_page_ex(SL_PART, part, true, true, false, fva, 4, false, true, false, snap, None) {
        TouchBeginResult::Done { .. } => {}
        other => panic!("store into part {part}: {other:?}"),
    }
    assert_eq!(part_state(coh, sid, part), PartState::Cpu);
}

/// Guest bytes of part 0 after 120 scattered 1-element CPU stores (every 128 bytes, offset 3: element-aligned runs
/// at 0, 128, ..), against an all-zero snapshot.
fn scattered_bytes() -> Box<[u8; 16384]> {
    let mut cpu = Box::new([0u8; 16384]);
    for k in 0..120usize { cpu[k * 128 + 3] = 0xa5; }
    cpu
}

/// A CPU merge of 120 scattered stores is joined into one range over every exact run, while an exact `diff_merge` still
/// finds all 120. Only with the caller's word that no unmarked writer is in flight; the counters record it.
#[test]
fn cpu_promoted_merge_coalesces() {
    let (mut coh, _tid, sid) = pt64();
    let zeros = Box::new([0u8; 16384]);
    cpu_store_bytes(&mut coh, sid, 0, 3, Some(&zeros));
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    let c = ch.iter().find(|c| c.stor_id == sid).expect("merge change");
    assert_eq!((c.merges & 1, c.parts & 1), (1, 0), "a snapshot diff-merge, not a full part upload");
    assert_eq!(coh.test_merge_coal(sid, 0).unwrap() & 1, 1, "settle_slot's promote marks it coalescible");
    assert!(coh.merge_coalesce_ok(sid, 0, 0));
    let cpu = scattered_bytes();
    let exact = coh.diff_merge(sid, 0, 0, &cpu, false);
    assert_eq!(exact.len(), 120, "exact diff: one run per changed element");
    let before = coh.pt_stats();
    let coal = coh.diff_merge_coalesced(sid, 0, 0, &cpu, false, MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS);
    assert_eq!(coal.len(), 1, "{coal:?}");
    assert!(coal.len() <= MERGE_COALESCE_MAX_RUNS);
    assert_eq!(coal[0], (exact[0].0, exact[119].1), "[first.lo, last.hi)");
    assert!(exact.iter().all(|&(lo, hi)| coal[0].0 <= lo && hi <= coal[0].1), "covers every CPU change");
    let after = coh.pt_stats();
    assert_eq!(after[PT_MERGE_COALESCED] - before[PT_MERGE_COALESCED], 1);
    assert_eq!(after[PT_MERGE_RUNS_SAVED] - before[PT_MERGE_RUNS_SAVED], 119);
    // Exact without the caller's word, joined with it.
    let j_exact = coh.diff_merge_jobs_ex(sid, 0, 0, &cpu, false, false);
    let s0 = coh.pt_stats()[PT_MERGE_COALESCED];
    assert_eq!(s0, after[PT_MERGE_COALESCED], "no proof: exact, nothing counted");
    let j_coal = coh.diff_merge_jobs_ex(sid, 0, 0, &cpu, false, true);
    assert_eq!(coh.pt_stats()[PT_MERGE_COALESCED], s0 + 1);
    assert!(!j_coal.is_empty() && j_coal.len() <= MERGE_COALESCE_MAX_RUNS, "{} jobs", j_coal.len());
    assert!(j_coal.len() < j_exact.len(), "coalesced {} vs exact {}", j_coal.len(), j_exact.len());
    let up: u64 = j_coal.iter().map(|j| j.bytes).sum();
    assert!(up >= exact[119].1 - exact[0].0, "the coalesced upload spans every change ({up} bytes)");
    // Dropping the merge (the readback form) clears the bit.
    let _ = coh.diff_merge(sid, 0, 0, &cpu, true);
    assert_eq!(coh.test_merge_coal(sid, 0).unwrap() & 1, 0);
    assert!(!coh.merge_coalesce_ok(sid, 0, 0));
    coh.handed_done();
    coh.assert_invariants();
}

/// GPU-side merges stay exact. (a) A GPU write mark on a `Cpu` part with a snapshot: its merge keeps all 120 runs. (b) A
/// GPU write mark on a `Both` part drops its pending CPU merge. Clusters beyond MAX_RUNS collapse only where joining is
/// allowed.
#[test]
fn gpu_merge_stays_exact() {
    let (mut coh, tid, sid) = pt64();
    let zeros = Box::new([0u8; 16384]);
    cpu_store_bytes(&mut coh, sid, 0, 3, Some(&zeros));
    let _ = coh.gpu_wrote_ep(tid, 3, 7);
    assert_eq!(part_state(&coh, sid, 0), PartState::Gpu);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    let c = ch.iter().find(|c| c.stor_id == sid).expect("gmerge upload");
    assert_eq!(c.merges & 1, 1);
    assert_eq!(coh.test_merge_coal(sid, 0).unwrap() & 1, 0, "a GPU merge is never coalescible");
    assert!(!coh.merge_coalesce_ok(sid, 0, 0));
    let cpu = scattered_bytes();
    let before = coh.pt_stats()[PT_MERGE_COALESCED];
    let jobs_proof = coh.diff_merge_jobs_ex(sid, 0, 0, &cpu, false, true);
    let jobs_exact = coh.diff_merge_jobs(sid, 0, 0, &cpu, false);
    assert_eq!(jobs_proof.len(), jobs_exact.len(), "even with the caller's proof: exact");
    assert_eq!(coh.pt_stats()[PT_MERGE_COALESCED], before);
    let exact = coh.diff_merge(sid, 0, 0, &cpu, false);
    assert_eq!(exact.len(), 120, "exact: the 119 untouched gaps between the CPU's stores are not uploaded");
    for w in exact.windows(2) { assert!(w[0].1 < w[1].0, "untouched gap kept: {w:?}"); }
    coh.handed_done();
    assert_eq!(part_state(&coh, sid, 0), PartState::Gpu);

    // (b) a pending CPU merge (Both, before handed_done) hit by a GPU write mark.
    let (mut coh, tid, sid) = pt64();
    cpu_store_bytes(&mut coh, sid, 1, 0, Some(&zeros));
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    assert_eq!(coh.test_merge_coal(sid, 0).unwrap() & 2, 2);
    let _ = coh.gpu_wrote_ep(tid, 1, 9);
    assert_eq!(part_state(&coh, sid, 1), PartState::Gpu);
    assert_eq!(coh.test_merge_coal(sid, 0).unwrap(), 0, "GPU write: the CPU merge and its bit are gone");
    assert!(!coh.merge_coalesce_ok(sid, 0, 1));
    coh.handed_done();
    coh.assert_invariants();

    // Six clusters 3000 bytes apart: exact keeps 6 runs, coalescible collapses (> MAX_RUNS) to one.
    let (mut coh, _tid, sid) = pt64();
    cpu_store_bytes(&mut coh, sid, 2, 0, Some(&zeros));
    let _ = sync_now_keep(&mut coh);
    let mut cpu = Box::new([0u8; 16384]);
    for k in 0..6usize { cpu[k * 3000 + 4] = 1; }
    assert_eq!(coh.diff_merge(sid, 0, 2, &cpu, false).len(), 6);
    let coal = coh.diff_merge_coalesced(sid, 0, 2, &cpu, false, MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS);
    assert_eq!(coal.len(), 1, "{coal:?}");
    coh.handed_done();
}

/// `sync_begin` without `handed_done` (the merges stay pending for diff_merge).
fn sync_now_keep(coh: &mut Coherence) -> Vec<CohChange> {
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    ch
}

/// A sync that merges only CPU stores doesn't reset `idle_since_sweep`; a GPU-side merge and a full part upload do.
#[test]
fn merges_only_change_keeps_idle_since_sweep() {
    let (mut coh, tid, sid) = pt64();
    let zeros = Box::new([0u8; 16384]);
    coh.test_set_idle_since_sweep(sid, 5);
    cpu_store_bytes(&mut coh, sid, 0, 3, Some(&zeros));
    let ch = sync_now(&mut coh);
    let c = ch.iter().find(|c| c.stor_id == sid).expect("merge change");
    assert_eq!((c.merges, c.parts), (1, 0));
    assert_eq!(coh.test_cpu_taken(sid).unwrap().2, 5, "CPU merges-only: idle stamp kept");
    // A full part upload (a store with no snapshot bytes): reset.
    coh.test_set_idle_since_sweep(sid, 7);
    cpu_store_bytes(&mut coh, sid, 2, 3, None);
    let ch = sync_now(&mut coh);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.parts & 4 != 0));
    assert_eq!(coh.test_cpu_taken(sid).unwrap().2, 0, "a full part upload resets it");
    // GPU-side merge (pending CPU merge of a Gpu part): reset (set after the mark, which resets it itself).
    cpu_store_bytes(&mut coh, sid, 1, 3, Some(&zeros));
    let _ = coh.gpu_wrote_ep(tid, 3, 7);
    coh.test_set_idle_since_sweep(sid, 6);
    let ch = sync_now(&mut coh);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.merges & 2 != 0));
    assert_eq!(coh.test_cpu_taken(sid).unwrap().2, 0, "a GPU-side merge resets it");
    coh.assert_invariants();
}

/// A writable PrivateTwin that the GPU has not used for 2 ticks, without rows and without a `Gpu` part, is retired: its
/// `Cpu` slot is not settled, later stores are skipped too, and the sync still looks at it. It is revived when a
/// descriptor row appears or the GPU uses it, and settled with exact diffs; if it is removed, nothing happens.
#[test]
fn idle_cpu_taken_retires_and_revives() {
    use std::sync::atomic::Ordering::SeqCst;
    let zeros = Box::new([0u8; 16384]);
    let retire_now = |coh: &mut Coherence, sid: StorId, part: usize| -> Vec<CohChange> {
        cpu_store_bytes(coh, sid, part, 3, Some(&zeros));
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
        coh.handed_done();
        ch
    };
    let (mut coh, tid, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    let ch = retire_now(&mut coh, sid, 0);
    assert!(ch.iter().all(|c| c.stor_id != sid), "retired: no upload change ({ch:?})");
    assert_eq!(part_state(&coh, sid, 0), PartState::Cpu, "the CPU keeps the part (no re-fault)");
    assert!(coh.test_cpu_taken(sid).unwrap().0 && coh.has_cpu_taken());
    let pt = coh.pt_stats();
    assert_eq!((pt[PT_CPU_TAKEN_RETIRED], pt[PT_CPU_TAKEN_SKIPPED], pt[PT_CPU_TAKEN_REVIVED]), (1, 1, 0));
    assert!(coh.diff_merge_jobs_ex(sid, 0, 0, &scattered_bytes(), false, true).is_empty(), "no src_merge job");
    assert_eq!(coh.sync_dirty.load(SeqCst), 1, "the sync window keeps entering while retired");
    // A store into another part is skipped as well, and not counted again.
    let ch = retire_now(&mut coh, sid, 1);
    assert!(ch.iter().all(|c| c.stor_id != sid));
    let pt = coh.pt_stats();
    assert_eq!((pt[PT_CPU_TAKEN_RETIRED], pt[PT_CPU_TAKEN_SKIPPED]), (1, 2));
    // Still without rows and idle: stays retired.
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.is_empty() && coh.test_cpu_taken(sid).unwrap().0);
    coh.assert_invariants();
    // A descriptor row appears: the next sync revives and settles it.
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| false, &mut ch, &mut mk);
    let c = ch.iter().find(|c| c.stor_id == sid).expect("revived in the same sync");
    assert_eq!((c.merges, c.parts), (0b11, 0), "both retired parts merge their snapshots");
    let mut cpu = Box::new([0u8; 16384]);
    cpu[3] = 0x11;
    cpu[9000] = 0x22;
    let rs = coh.diff_merge(sid, 0, 0, &cpu, false);
    assert_eq!(rs.len(), 2, "exactly the CPU's changes since the pre-retirement snapshot: {rs:?}");
    coh.handed_done();
    assert!(!coh.test_cpu_taken(sid).unwrap().0 && !coh.has_cpu_taken());
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_REVIVED], 1);
    for p in 0..4 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    assert_eq!(coh.sync_dirty.load(SeqCst), 0, "nothing pending after the revive");
    coh.assert_invariants();

    // GPU use: sync_one_mips revives and settles at once.
    let (mut coh, tid2, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    let _ = retire_now(&mut coh, sid, 2);
    assert!(coh.test_cpu_taken(sid).unwrap().0);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_one_mips(tid2, u32::MAX, &mut ch, &mut mk);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.merges & 4 != 0), "{ch:?}");
    assert!(!coh.test_cpu_taken(sid).unwrap().0);
    assert_eq!(coh.test_cpu_taken(sid).unwrap().1, coh.gpu_idle_clock(), "use stamped");
    coh.handed_done();
    let _ = sync_now(&mut coh);
    assert!(!coh.has_cpu_taken());
    coh.assert_invariants();

    // GPU write mark: revives first, then the written Cpu part takes the GPU side.
    let (mut coh, tid3, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    let _ = retire_now(&mut coh, sid, 0);
    let _ = coh.gpu_wrote_ep(tid3, 3, 21);
    assert!(!coh.test_cpu_taken(sid).unwrap().0);
    assert_eq!(part_state(&coh, sid, 0), PartState::Gpu);
    assert_eq!(coh.pt_stats()[PT_CPU_MARK_MERGED], 1, "the retired snapshot became the exact GPU-side merge");
    let ch = sync_now(&mut coh);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.merges & 1 != 0));
    coh.assert_invariants();

    // Removed while retired: dropped, nothing re-queued or counted.
    let (mut coh, tid5, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    let _ = retire_now(&mut coh, sid, 0);
    let _ = coh.remove(tid5, 0);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.iter().all(|c| c.stor_id != sid) && !coh.has_cpu_taken());
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_REVIVED], 0);
    let _ = tid;
}

/// NEVER retired when (a) the GPU used it within 2 ticks, (b) a part is `Gpu`, (c) a descriptor row or pin reaches it,
/// (e) a CPU part has no snapshot, (f) it is read-only.
#[test]
fn never_retires_unless_idle_rowless_and_gpu_free() {
    let zeros = Box::new([0u8; 16384]);
    let settles = |coh: &mut Coherence, sid: StorId, part: usize, rowless: bool, snap: bool| -> bool {
        cpu_store_bytes(coh, sid, part, 3, if snap { Some(&*zeros) } else { None });
        let (mut ch, mut mk, mut mk2) = (Vec::new(), Vec::new(), Vec::new());
        // As the host's texSync: sync_begin, then confirm_marks (memMark done: clears `marking`), then handed_done.
        let stamp = coh.sync_begin_with_filter(|_| rowless, &mut ch, &mut mk);
        coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
        coh.handed_done();
        ch.iter().any(|c| c.stor_id == sid && ((c.merges | c.parts) >> part) & 1 != 0)
    };
    // (a) recently GPU-touched: 0 and 1 ticks since the last use.
    let (mut coh, tid, sid) = pt64();
    assert!(settles(&mut coh, sid, 0, true, true), "0 ticks: settled");
    coh.tick_gpu_idle_clock();
    assert!(settles(&mut coh, sid, 1, true, true), "1 tick: settled");
    // A GPU use restarts the count (activate_prepare is a GPU use; unpin after).
    coh.tick_gpu_idle_clock();
    let _ = coh.activate_prepare(tid);
    coh.unpin_stor(sid);
    assert!(settles(&mut coh, sid, 2, true, true), "just used: settled");
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    assert!(!settles(&mut coh, sid, 3, true, true), "2 ticks idle: retired");
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_RETIRED], 1);
    coh.assert_invariants();

    // (b) n_gpu > 0: never retired; and a retired storage whose part turns Gpu is revived at the next sync.
    let (mut coh, _tid, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    coh.set_part_state(sid, 0, 3, PartState::Gpu);
    assert!(settles(&mut coh, sid, 0, true, true), "a Gpu part: settled, never retired");
    assert!(!coh.test_cpu_taken(sid).unwrap().0);
    let (mut coh, _tid, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    assert!(!settles(&mut coh, sid, 0, true, true));
    assert!(coh.test_cpu_taken(sid).unwrap().0);
    coh.set_part_state(sid, 0, 3, PartState::Gpu);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.iter().any(|c| c.stor_id == sid && c.merges & 1 != 0), "revived: {ch:?}");
    assert!(!coh.test_cpu_taken(sid).unwrap().0);
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_REVIVED], 1);

    // (c) a descriptor row / pin reaches it: settled.
    let (mut coh, _tid, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    assert!(settles(&mut coh, sid, 0, false, true));
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_RETIRED], 0);

    // (e) a Cpu part without a snapshot (a later GPU mark could not merge it): settled.
    let (mut coh, _tid, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    assert!(settles(&mut coh, sid, 0, true, false));
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_RETIRED], 0);

    // (f) Read-only storages.
    let mut coh = Coherence::new();
    let (_t, sid_ro, _mk) = ro_add(&mut coh, VA_RO, 64 * 1024, 77, false, &[611], false);
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(!coh.test_cpu_taken(sid_ro).unwrap().0);
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_RETIRED], 0);
    coh.assert_invariants();
}

/// The GPU-idle clock ticks every IDLE_CLOCK_SYNCS syncs and with every demat sweep.
#[test]
fn idle_clock_ticks() {
    let mut coh = Coherence::new();
    assert_eq!(coh.gpu_idle_clock(), 0);
    for _ in 0..IDLE_CLOCK_SYNCS - 1 { let _ = sync_now(&mut coh); }
    assert_eq!(coh.gpu_idle_clock(), 0);
    let _ = sync_now(&mut coh);
    assert_eq!(coh.gpu_idle_clock(), 1);
    let _ = coh.demat_sweep_cands(4);
    assert_eq!(coh.gpu_idle_clock(), 2);
}

/// `pt64()`'s storage, retired with CPU stores into `parts`.
fn retired_twin(parts: &[usize]) -> (Coherence, u32, StorId) {
    let zeros = Box::new([0u8; 16384]);
    let (mut coh, tid, sid) = pt64();
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    for &p in parts { cpu_store_bytes(&mut coh, sid, p, 3, Some(&zeros)); }
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.iter().all(|c| c.stor_id != sid), "retired: nothing settled ({ch:?})");
    assert!(coh.test_cpu_taken(sid).unwrap().0);
    for &p in parts { assert!(coh.test_has_snap(sid, 0, p) && part_state(&coh, sid, p) == PartState::Cpu); }
    (coh, tid, sid)
}

/// A writable texture that a command list binds, clears or copies outside any descriptor row comes as `id |
/// SYNC_ONE_WRITABLE_USE` before the submit. `revive_prepare` ignores such an id; the sync revives the storage and merges
/// its CPU stores into the twin NOW, so the list reads current bytes, and its write mark finds `Both` parts.
#[test]
fn tagged_writable_use_revives_and_settles() {
    let (mut coh, tid, sid) = retired_twin(&[0, 2]);
    let tagged = tid | SYNC_ONE_WRITABLE_USE;
    let st0 = coh.test_stor_view(sid).unwrap();
    let use0 = coh.test_cpu_taken(sid).unwrap().1;
    assert_eq!(coh.revive_prepare(tagged), None, "texRevive(tagged): no pin, no current()");
    assert_eq!(coh.test_stor_view(sid).unwrap(), st0, "no announce");
    assert_eq!(coh.test_cpu_taken(sid).unwrap().0, true, "revive_prepare(tagged) does not touch retirement");
    assert_eq!(coh.test_cpu_taken(sid).unwrap().1, use0);
    coh.tick_gpu_idle_clock();
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    assert_eq!(coh.sync_one_mips(tagged, 0x1, &mut ch, &mut mk), 0);
    let c = ch.iter().find(|c| c.stor_id == sid).expect("settled by the tagged sync, before the GPU work");
    assert_eq!((c.merges, c.parts), (0b101, 0), "exact snapshot diff-merges of both retired parts");
    let (taken, use1, _) = coh.test_cpu_taken(sid).unwrap();
    assert!(!taken, "revived");
    assert_eq!(use1, coh.gpu_idle_clock(), "GPU use stamped");
    assert_eq!(coh.test_stor_view(sid).unwrap(), st0);
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_REVIVED], 1);
    let mut cpu = Box::new([0u8; 16384]);
    cpu[3] = 0x5a;
    cpu[4000] = 0x6b;
    assert_eq!(coh.diff_merge(sid, 0, 0, &cpu, false).len(), 2, "exactly the CPU's changes");
    coh.handed_done();
    for p in 0..4 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    // The list's post-submit write mark (render target / clear / copy destination).
    let merged0 = coh.pt_stats()[PT_CPU_MARK_MERGED];
    let _ = coh.gpu_wrote_ep(tid, 1, 5);
    for p in 0..4 { assert_eq!(part_state(&coh, sid, p), PartState::Gpu); }
    assert_eq!(coh.pt_stats()[PT_CPU_MARK_MERGED], merged0, "no stale CPU merge pending over the GPU write");
    let _ = sync_now(&mut coh);
    assert!(!coh.has_cpu_taken());
    coh.assert_invariants();

    // Without that, the write mark revives too late, and the old CPU stores are merged over the GPU's newer bytes.
    let (mut coh, tid, sid) = retired_twin(&[0]);
    let _ = coh.gpu_wrote_ep(tid, 1, 5);
    assert_eq!(coh.pt_stats()[PT_CPU_MARK_MERGED], 1, "the hazard the tagged pre-submit sync removes");
    let _ = (coh, sid);
}

/// On a target in use (nothing retired, no `Cpu` part) the tagged calls change nothing but the stamp of the GPU use. Used
/// at every submit it is never retired, however often the CPU also stores into it; unused for 2 ticks, it is.
#[test]
fn tagged_use_on_hot_target_is_o1_and_keeps_it_live() {
    use std::sync::atomic::Ordering::SeqCst;
    let zeros = Box::new([0u8; 16384]);
    let (mut coh, tid, sid) = pt64();
    let tagged = tid | SYNC_ONE_WRITABLE_USE;
    for _ in 0..3 { coh.tick_gpu_idle_clock(); }
    let st0 = coh.test_stor_view(sid).unwrap();
    let pt0 = coh.pt_stats();
    let dirty0 = coh.sync_dirty.load(SeqCst);
    for _ in 0..1000 {
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        assert_eq!(coh.revive_prepare(tagged), None);
        assert_eq!(coh.sync_one_mips(tagged, u32::MAX, &mut ch, &mut mk), 0);
        assert!(ch.is_empty() && mk.is_empty());
    }
    assert_eq!(coh.test_stor_view(sid).unwrap(), st0);
    assert_eq!(coh.pt_stats(), pt0);
    assert_eq!(coh.sync_dirty.load(SeqCst), dirty0);
    assert_eq!(coh.test_cpu_taken(sid).unwrap().1, coh.gpu_idle_clock(), "GPU use stamped");
    for p in 0..4 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    // Id 0 and unknown ids: nothing happens.
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    assert_eq!(coh.sync_one_mips(SYNC_ONE_WRITABLE_USE, 0, &mut ch, &mut mk), 0);
    assert_eq!(coh.sync_one_mips(SYNC_ONE_WRITABLE_USE | 0xF_FFFF, 0, &mut ch, &mut mk), 0);
    assert!(ch.is_empty() && mk.is_empty());
    // An untagged revive announces the storage again (announced_seq).
    assert_eq!(coh.revive_prepare(tid), None);
    let st1 = coh.test_stor_view(sid).unwrap();
    assert!(st1 != st0, "untagged revive: announce");

    // Used every submit (one clock tick apart): the CPU's stores settle at each sync, never retired.
    for p in 0..4usize {
        coh.tick_gpu_idle_clock();
        cpu_store_bytes(&mut coh, sid, p, 3, Some(&zeros));
        let (mut ch, mut mk, mut mk2) = (Vec::new(), Vec::new(), Vec::new());
        let stamp = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);   // no rows: its RTV pin is long gone
        coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
        coh.handed_done();
        assert!(ch.iter().any(|c| c.stor_id == sid && (c.merges >> p) & 1 != 0), "submit {p}: settled ({ch:?})");
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let _ = coh.sync_one_mips(tagged, u32::MAX, &mut ch, &mut mk);
    }
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_RETIRED], 0, "a target in use is never retired");
    // Control: no tagged use for 2 ticks -> retired.
    coh.tick_gpu_idle_clock();
    coh.tick_gpu_idle_clock();
    cpu_store_bytes(&mut coh, sid, 0, 3, Some(&zeros));
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin_with_filter(|_| true, &mut ch, &mut mk);
    coh.handed_done();
    assert!(ch.iter().all(|c| c.stor_id != sid) && coh.test_cpu_taken(sid).unwrap().0);
    assert_eq!(coh.pt_stats()[PT_CPU_TAKEN_RETIRED], 1);
    coh.assert_invariants();
}

/// A raw GPU write over a retired storage revives it and drops the snapshots of exactly the `Cpu` parts it overlaps: the
/// next sync uploads those parts whole, since a diff could miss the raw bytes. The other parts keep their exact diff.
#[test]
fn raw_write_over_retired_part_uploads_it_whole() {
    let zeros = Box::new([0u8; 16384]);
    let (mut coh, _tid, sid) = retired_twin(&[0, 1]);
    let n = coh.invalidate_raw_write_page_ep(SL_PART, PART_BYTES + 64, PART_BYTES + 128, 3);
    assert_eq!(n, 0, "no Both part to invalidate (the retired parts are Cpu)");
    assert!(!coh.test_cpu_taken(sid).unwrap().0, "a raw write is a GPU use: revived");
    assert!(coh.test_has_snap(sid, 0, 0), "part 0 (not written) keeps its exact snapshot");
    assert!(!coh.test_has_snap(sid, 0, 1), "part 1 (written): snapshot dropped");
    assert_eq!(part_state(&coh, sid, 1), PartState::Cpu);
    let ch = sync_now(&mut coh);
    let c = ch.iter().find(|c| c.stor_id == sid).expect("settled at the next sync");
    assert_eq!((c.merges, c.parts), (0b01, 0b10), "part 0 diff-merges, part 1 uploads whole");
    for p in 0..4 { assert_eq!(part_state(&coh, sid, p), PartState::Both); }
    coh.assert_invariants();

    // Revived but not settled yet: a second raw write before the next sync still drops the snapshot it overlaps.
    let (mut coh, _tid, sid) = retired_twin(&[0, 1]);
    let _ = coh.invalidate_raw_write_page_ep(SL_PART, PART_BYTES, PART_BYTES + 8, 4);
    let _ = coh.invalidate_raw_write_page_ep(SL_PART, 0, 8, 5);
    assert!(!coh.test_has_snap(sid, 0, 0) && !coh.test_has_snap(sid, 0, 1), "both written parts upload whole");
    let ch = sync_now(&mut coh);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.parts == 0b11 && c.merges == 0), "{ch:?}");
    // Settled: later stores and raw writes behave as for any storage.
    cpu_store_bytes(&mut coh, sid, 2, 3, Some(&zeros));
    let _ = coh.invalidate_raw_write_page_ep(SL_PART, 2 * PART_BYTES, 2 * PART_BYTES + 8, 6);
    assert!(coh.test_has_snap(sid, 0, 2), "settled since the revive: snapshot kept (path unchanged)");
    let _ = sync_now(&mut coh);
    coh.assert_invariants();
    let (mut coh, tid, sid) = retired_twin(&[0, 1]);
    assert_eq!(coh.revive_prepare(tid), None, "untagged revive (view creation / bridge): re-queues only");
    assert!(!coh.test_cpu_taken(sid).unwrap().0 && coh.test_has_snap(sid, 0, 1));
    let _ = coh.invalidate_raw_write_page_ep(SL_PART, PART_BYTES, PART_BYTES + 8, 7);
    assert!(coh.test_has_snap(sid, 0, 0) && !coh.test_has_snap(sid, 0, 1), "revived, unsettled: overlapped part dropped");
    let ch = sync_now(&mut coh);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.parts == 0b10 && c.merges == 0b01), "{ch:?}");
    coh.assert_invariants();
    // The tagged sync settles at once: nothing is left for a later raw write.
    let (mut coh, tid, sid) = retired_twin(&[0]);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_one_mips(tid | SYNC_ONE_WRITABLE_USE, u32::MAX, &mut ch, &mut mk);
    coh.handed_done();
    cpu_store_bytes(&mut coh, sid, 3, 3, Some(&zeros));
    let _ = coh.invalidate_raw_write_page_ep(SL_PART, 3 * PART_BYTES, 3 * PART_BYTES + 8, 8);
    assert!(coh.test_has_snap(sid, 0, 3), "settled by the hook: unchanged raw-write path");
    let _ = sync_now(&mut coh);
    coh.assert_invariants();

    // Never retired: a Both part -> Cpu + full upload; a Cpu part keeps its snapshot.
    let (mut coh, _tid, sid) = pt64();
    assert_eq!(coh.invalidate_raw_write_page_ep(SL_PART, PART_BYTES + 64, PART_BYTES + 128, 3), 1);
    let ch = sync_now(&mut coh);
    assert!(ch.iter().any(|c| c.stor_id == sid && c.parts == 0b10 && c.merges == 0));
    let (mut coh, _tid, sid) = pt64();
    cpu_store_bytes(&mut coh, sid, 1, 3, Some(&zeros));
    let _ = coh.invalidate_raw_write_page_ep(SL_PART, PART_BYTES + 64, PART_BYTES + 128, 3);
    assert!(coh.test_has_snap(sid, 0, 1), "not retired: snapshot kept (path unchanged)");
    let _ = sync_now(&mut coh);
    coh.assert_invariants();
}

use super::coh_diag::{
    CohTwinPhys, TWIN_CLS_ACTIVE, TWIN_CLS_FUNMAP, TWIN_CLS_GPU_LOST, TWIN_CLS_OV_PHYS, TWIN_CLS_SAMEVA_OLD, TWIN_CLS_WR,
    TWIN_CLS_ZCONV, TWIN_PHYS_CHUNK_MAX, TWIN_REACH_DEAD, TWIN_REACH_LIVE, TWIN_REACH_ROWLESS,
};
use super::ids::{RowId, TexId};
use super::ra::ResourceAuthority;
use super::surface::{PlacedKey, ViewDesc};

/// A storage of layout `family` whose mapped parts are all `s` (`Stale` = as added).
fn coh_add_tex(coh: &mut Coherence, va: u64, family: u8, handle: u32, writable: bool, pages: &[u32], s: PartState) -> (u32, StorId) {
    let bytes = pages.len() as u64 * MEM_PAGE;
    let l = CohLayout { family, ..layout(va, bytes, 512) };
    let (tid, sid, fresh) = coh.add(l, Some(Box::new(tex_all(bytes, 512))), handle, 0, writable, pages).unwrap();
    assert!(fresh, "distinct families never join");
    if s != PartState::Stale {
        for si in 0..pages.len() {
            for p in 0..4 {
                if pages[si] != MEM_NONE { coh.set_part_state(sid, si, p, s); }
            }
        }
    }
    coh.unpin_stor(sid);
    (tid, sid)
}
fn coh_walk(coh: &Coherence, gfx: &ResourceAuthority, cap: usize) -> Vec<CohTwinPhys> {
    let (mut cur, mut all) = (0u32, Vec::new());
    loop {
        let v = coh.twin_phys_chunk(gfx, &mut cur, cap);
        if v.is_empty() { return all; }
        assert!(v.len() <= cap.min(TWIN_PHYS_CHUNK_MAX));
        all.extend(v);
    }
}
fn coh_rec(v: &[CohTwinPhys], sid: StorId) -> CohTwinPhys {
    let m: Vec<_> = v.iter().filter(|r| r.stor_id == sid.0).collect();
    assert_eq!(m.len(), 1, "storage {sid:?} listed exactly once");
    *m[0]
}

#[test]
fn same_va_order_uses_announced_seq() {
    let gfx = ResourceAuthority::new(8);
    // A (2 pages) is announced before B (1 page) at the same base VA: A is the old one.
    let mut coh = Coherence::new();
    let (ta, a) = coh_add_tex(&mut coh, VA, 1, 1, false, &[10, 11], PartState::Both);
    let (_tb, b) = coh_add_tex(&mut coh, VA, 2, 2, false, &[10], PartState::Both);
    assert!(a.0 < b.0);
    assert_eq!(coh.mem_stats().same_va_ro_older_bytes, 2 * MEM_PAGE, "A is older");
    let v = coh_walk(&coh, &gfx, 64);
    assert_eq!((coh_rec(&v, a).cls, coh_rec(&v, b).cls), (TWIN_CLS_SAMEVA_OLD, TWIN_CLS_OV_PHYS));

    // Announcing A again makes B the old one although A keeps the LOWER StorId.
    let _ = coh.revive_prepare(ta);
    assert!(coh.stor(a).unwrap().announced_seq > coh.stor(b).unwrap().announced_seq);
    assert_eq!(coh.mem_stats().same_va_ro_older_bytes, MEM_PAGE, "B is older");
    let v = coh_walk(&coh, &gfx, 64);
    assert_eq!((coh_rec(&v, a).cls, coh_rec(&v, b).cls), (TWIN_CLS_OV_PHYS, TWIN_CLS_SAMEVA_OLD));
    coh.assert_invariants();

    // A recycled StorId: the newest storage gets the lowest id.
    let mut coh = Coherence::new();
    let (tx, x) = coh_add_tex(&mut coh, VA + 0x100_0000, 1, 3, false, &[20], PartState::Both);
    let (_to, old) = coh_add_tex(&mut coh, VA, 1, 4, false, &[21, 22], PartState::Both);
    let _ = coh.remove(tx, 0);
    if let Some(st) = coh.stor_mut(x) { st.told = true; }
    let _ = coh.reap_dead();
    let (_tn, new) = coh_add_tex(&mut coh, VA, 2, 5, false, &[21], PartState::Both);
    assert_eq!(new, x, "StorId recycled");
    assert!(new.0 < old.0);
    assert_eq!(coh.mem_stats().same_va_ro_older_bytes, 2 * MEM_PAGE, "the storage with the higher id is the old one");
    let v = coh_walk(&coh, &gfx, 64);
    assert_eq!(coh_rec(&v, old).cls, TWIN_CLS_SAMEVA_OLD);
    assert_ne!(coh_rec(&v, new).cls, TWIN_CLS_SAMEVA_OLD);
}

#[test]
fn twin_phys_chunk_classes_first_match_wins() {
    let gfx = ResourceAuthority::new(8);
    let mut coh = Coherence::new();
    let at = |k: u64| VA + k * 0x100_0000;
    let (_t, lost) = coh_add_tex(&mut coh, at(0), 1, 10, false, &[30], PartState::Stale);
    coh.mark_dematerialized(lost);
    let (_t, wr) = coh_add_tex(&mut coh, at(1), 1, 11, true, &[31], PartState::Gpu);
    let (_t, funmap) = coh_add_tex(&mut coh, at(2), 1, 12, false, &[MEM_NONE, MEM_NONE], PartState::Stale);
    let (_t, zconv) = coh_add_tex(&mut coh, at(3), 1, 13, false, &[33], PartState::Cpu);
    // Same base VA, layouts of one family group (4 / 5: reinterpretable): not SAMEVA_OLD, but the bytes are shared.
    let (_t, ra) = coh_add_tex(&mut coh, at(4), 4, 14, false, &[34], PartState::Both);
    let (_t, rb) = coh_add_tex(&mut coh, at(4), 5, 15, false, &[34], PartState::Both);
    // Same base VA, a newer WRITABLE peer: not SAMEVA_OLD either.
    let (_t, wo) = coh_add_tex(&mut coh, at(5), 1, 16, false, &[35], PartState::Both);
    let (_t, ww) = coh_add_tex(&mut coh, at(5), 2, 17, true, &[36], PartState::Both);
    // Two VAs on one physical page.
    let (_t, pa) = coh_add_tex(&mut coh, at(6), 1, 18, false, &[37], PartState::Both);
    let (_t, pb) = coh_add_tex(&mut coh, at(7), 1, 19, false, &[37], PartState::Both);
    let (_t, act) = coh_add_tex(&mut coh, at(8), 1, 20, false, &[38], PartState::Both);
    // An unconverted twin of a newer same-VA storage: ZCONV wins over SAMEVA_OLD.
    let (_t, zs) = coh_add_tex(&mut coh, at(9), 1, 21, false, &[39], PartState::Cpu);
    let (_t, zn) = coh_add_tex(&mut coh, at(9), 2, 22, false, &[40], PartState::Both);

    let v = coh_walk(&coh, &gfx, 64);
    for (sid, cls, what) in [
        (lost, TWIN_CLS_GPU_LOST, "lost"), (wr, TWIN_CLS_WR, "wr"), (funmap, TWIN_CLS_FUNMAP, "funmap"),
        (zconv, TWIN_CLS_ZCONV, "zconv"), (ra, TWIN_CLS_OV_PHYS, "reinterpret a"), (rb, TWIN_CLS_OV_PHYS, "reinterpret b"),
        (wo, TWIN_CLS_ACTIVE, "newer writable peer"), (ww, TWIN_CLS_WR, "writable peer"),
        (pa, TWIN_CLS_OV_PHYS, "phys a"), (pb, TWIN_CLS_OV_PHYS, "phys b"), (act, TWIN_CLS_ACTIVE, "active"),
        (zs, TWIN_CLS_ZCONV, "zconv before sameva"), (zn, TWIN_CLS_ACTIVE, "newest at its VA"),
    ] {
        assert_eq!(coh_rec(&v, sid).cls, cls, "{what}");
    }
    let r = coh_rec(&v, act);
    assert_eq!((r.handle, r.layout_bytes), (20, MEM_PAGE));

    // The classes partition the live storages exactly as mem_stats counts them.
    let b = coh.mem_stats();
    let bytes = |c: u8| v.iter().filter(|r| r.cls == c).map(|r| r.layout_bytes).sum::<u64>();
    assert_eq!(v.len() as u64, b.live_textures);
    assert_eq!((bytes(TWIN_CLS_GPU_LOST), bytes(TWIN_CLS_WR), bytes(TWIN_CLS_FUNMAP)), (b.gpu_lost_bytes, b.wr_bytes, b.full_unmap_ro_bytes));
    assert_eq!(v.iter().map(|r| r.layout_bytes).sum::<u64>(), b.est_gpu_bytes + b.gpu_lost_bytes);

    // Chunking: any cap lists every live storage once, in order; removed storages are skipped.
    for cap in [1usize, 2, 5, 13, 14] { assert_eq!(coh_walk(&coh, &gfx, cap), v, "cap {cap}"); }
    let mut cur = 0;
    assert!(coh.twin_phys_chunk(&gfx, &mut cur, 0).is_empty());
    assert_eq!(cur, 0, "zero capacity does not advance");
    let _ = coh.remove(_t, 0);
    let v2 = coh_walk(&coh, &gfx, 3);
    assert_eq!(v2.len(), v.len() - 1);
    assert!(v2.iter().all(|r| r.stor_id != zn.0));
}

#[test]
fn twin_phys_chunk_reach_needs_every_row_two_exact_censuses_dead() {
    let mut coh = Coherence::new();
    let mut gfx = ResourceAuthority::new(64);
    let mut add = |k: u64| {
        let (tag, sid) = coh_add_tex(&mut coh, VA + k * 0x100_0000, 1, 100 + k as u32, false, &[50 + k as u32], PartState::Both);
        (tag, sid)
    };
    let twins: Vec<(u32, StorId)> = (0..6).map(&mut add).collect();
    let surface = |gfx: &mut ResourceAuthority, k: usize| -> TexId {
        let key = PlacedKey {
            va: VA + k as u64 * 0x100_0000, dim: 3, samples: 1, has_stencil: false, width: 256, height: 256, depth: 1,
            mips: 1, format: 98, layout: 0, flags: 0,
        };
        let t = gfx.create_texture(key, MEM_PAGE, false).tex_id;
        gfx.set_user_data(t, twins[k].0, 0).unwrap();
        t
    };
    let bind = |gfx: &mut ResourceAuthority, t: TexId, level: u16| -> (RowId, u32) {
        let vd = ViewDesc { format: 98, view_type: 2, base_level: level, levels: 1, slices: 1, ..ViewDesc::default() };
        let o = gfx.bind_view_row(t, vd, false, u32::from(level), 0).unwrap();
        (o.row_id, o.row_gen)
    };
    // Storages: 0 two dead rows; 1 one dead, one live row; 2 no rows; 3 no surface; 4 a dead row and a target pin; 5 a
    // dead row and a releasing one.
    let s: Vec<Option<TexId>> = (0..6).map(|k| (k != 3).then(|| surface(&mut gfx, k))).collect();
    let _ = [bind(&mut gfx, s[0].unwrap(), 0), bind(&mut gfx, s[0].unwrap(), 1)];
    let _ = bind(&mut gfx, s[1].unwrap(), 0);
    let live = bind(&mut gfx, s[1].unwrap(), 1);
    let _ = bind(&mut gfx, s[4].unwrap(), 0);
    gfx.pin_target(s[4].unwrap()).unwrap();
    let _ = bind(&mut gfx, s[5].unwrap(), 0);
    let rel = bind(&mut gfx, s[5].unwrap(), 1);
    let _ = gfx.drop_row(rel.0, rel.1);

    let reach = |coh: &Coherence, gfx: &ResourceAuthority, cap: usize| -> Vec<u8> {
        let v = coh_walk(coh, gfx, cap);
        twins.iter().map(|&(_, sid)| coh_rec(&v, sid).reach).collect()
    };
    let census = |gfx: &mut ResourceAuthority, frame: u64, seen: &[(RowId, u32)]| {
        gfx.desc_census_begin();
        for &(r, g) in seen { gfx.touch_row_census(r, g); }
        gfx.desc_census_end();
        gfx.note_exact_census(frame)
    };
    let (l, d, r) = (TWIN_REACH_LIVE, TWIN_REACH_DEAD, TWIN_REACH_ROWLESS);
    assert_eq!(reach(&coh, &gfx, 64), [l, l, r, l, l, l], "no exact census yet: nothing is dead");
    census(&mut gfx, 30, &[live]);
    assert_eq!(reach(&coh, &gfx, 64), [l, l, r, l, l, l], "one missed census is not enough");
    census(&mut gfx, 60, &[live]);
    for cap in [1usize, 4, 64] {
        assert_eq!(reach(&coh, &gfx, cap), [d, l, r, l, l, l], "cap {cap}: every row must be dead; pins / releasing keep L");
    }
    // The live row disappears from the heaps: dead after two more censuses.
    census(&mut gfx, 90, &[]);
    assert_eq!(reach(&coh, &gfx, 64)[1], l);
    census(&mut gfx, 120, &[]);
    assert_eq!(reach(&coh, &gfx, 64)[1], d);
    // A new row restarts the count for its storage; the releasing row's end lets storage 5 become dead.
    let fresh = bind(&mut gfx, s[0].unwrap(), 2);
    gfx.exec_row_freed(rel.0, rel.1);
    gfx.unpin_target(s[4].unwrap()).unwrap();
    assert_eq!(reach(&coh, &gfx, 64), [l, d, r, l, d, d]);
    let _ = fresh;
    // Two surfaces on one storage's tag: one live row on either keeps it live.
    let extra = surface(&mut gfx, 1);
    let _ = bind(&mut gfx, extra, 0);
    assert_eq!(reach(&coh, &gfx, 64)[1], l);
}

/// `slices` slices of 128 KiB: level 0 = slab offset 0 (64 KiB), level 1 = the 64 KiB behind it.
fn slices_layout(va: u64, slices: u32) -> (CohLayout, Box<CohTexAll>) {
    let (mut lay, mut ta) = layout_of_7_mips_and_tex_all(va);
    let p = &mut ta.plane[0];
    (p.slab, p.slabs, p.levels, p.tail) = (2 * MEM_PAGE, slices, 2, 2);
    p.bytes = p.slab * u64::from(slices);
    p.level[0] = CohTexLevel { base: 0, bytes: MEM_PAGE, pitch: 1, w: 64, h: 64, d: slices, ..Default::default() };
    p.level[1] = CohTexLevel { base: MEM_PAGE, bytes: MEM_PAGE, pitch: 1, w: 32, h: 32, d: slices, ..Default::default() };
    ta.bytes = ta.plane[0].bytes;
    (lay.bytes, lay.plane_bytes[0], lay.levels, lay.slices, lay.width, lay.height) = (ta.bytes, ta.bytes, 2, slices, 64, 64);
    (lay, ta)
}
/// A writable texture with a twin of its own, on pages 900 and up, every part `Both`.
fn all_both(lay: CohLayout, ta: Box<CohTexAll>) -> (Coherence, u32, StorId) {
    let mut coh = Coherence::new();
    let pages: Vec<u32> = (0..(lay.bytes / MEM_PAGE) as u32).map(|k| 900 + k).collect();
    let (tid, sid, _) = coh.add_ex(lay, Some(ta), 3301, 0, true, &pages, false).unwrap();
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Both, &[]);
    coh.unpin_stor(sid);
    (coh, tid, sid)
}
/// The CPU accesses the first bytes of slot `slot`: the write-backs into game memory, as (level, slice).
fn written_back(coh: &mut Coherence, va: u64, slot: u32, store: bool) -> Vec<(u32, u32)> {
    let bytes = Box::new([0u8; 16384]);
    match coh.touch_begin_page_ex(900 + slot, 0, store, true, false, va + u64::from(slot) * MEM_PAGE, 4, false, true, false, Some(&bytes), None) {
        TouchBeginResult::Readback { items } => {
            let q: Vec<_> = items.iter().map(|i| (i.stor_id, i.slot_idx, i.part as usize, i.lo, i.hi, i.has_merge)).collect();
            coh.touch_readback_jobs(None, &q, false).iter().filter(|j| j.to_title != 0).map(|j| (u32::from(j.level), u32::from(j.slice))).collect()
        }
        _ => Vec::new(),
    }
}
const LEVEL0: CohArea = CohArea { levels: 1, slice: 0, slices: 1 };

/// The game puts new bytes into level 1's memory by address and tells nobody; it draws into level 0; the CPU comes to
/// level 1. The texture's old level 1 must not go over the new bytes. Level 0, which was drawn, is still written back.
/// With a mark for the whole texture the old level 1 does come back.
#[test]
fn a_draw_into_one_level_leaves_the_others_alone() {
    let va = 0x7_9600_0000u64;
    for store in [false, true] {
        for whole in [false, true] {
            let (lay, ta) = layout_of_7_mips_and_tex_all(va);
            let (mut coh, tid, sid) = all_both(lay, ta);
            let marks = coh.gpu_wrote_areas_ep(tid, if whole { &[] } else { &[LEVEL0] }, 1, 5);
            assert_eq!(marks.len(), if whole { 32 } else { 16 });
            assert_eq!(coh.test_slot_part(sid, 2, 0).unwrap().0, if whole { PartState::Gpu } else { PartState::Both });
            assert_eq!(written_back(&mut coh, va, 2, store), if whole { vec![(1, 0)] } else { vec![] }, "store {store}");
            assert_eq!(written_back(&mut coh, va, 4, store), vec![(0, 0)], "store {store}: level 0 was drawn");
            coh.assert_invariants();
        }
    }
}

/// The same with the slices of an array, and with several areas in one mark.
#[test]
fn a_draw_into_one_slice_leaves_the_others_alone() {
    let va = 0x7_9600_0000u64;
    let (lay, ta) = slices_layout(va, 4);
    // Slots: slice * 2 + level.
    let areas = [CohArea { levels: 2, slice: 2, slices: 2 }, LEVEL0];
    let drawn = |slot: u32| [0, 5, 7].contains(&slot);
    for whole in [false, true] {
        let (mut coh, tid, _) = all_both(lay, ta.clone());
        let _ = coh.gpu_wrote_areas_ep(tid, if whole { &[] } else { &areas }, 1, 5);
        for slot in 0..8 {
            let want = if whole || drawn(slot) { vec![(slot % 2, slot / 2)] } else { vec![] };
            assert_eq!(written_back(&mut coh, va, slot, false), want, "whole {whole}, slot {slot}");
        }
        coh.assert_invariants();
    }
}

/// A texture that was freed counts as alive again as soon as one level of it is drawn; the others stay out of date.
#[test]
fn a_freed_texture_lives_again_with_one_level_drawn() {
    let (lay, ta) = layout_of_7_mips_and_tex_all(0x7_9600_0000);
    let (mut coh, tid, sid) = all_both(lay, ta);
    coh.mark_dematerialized(sid);
    assert!(coh.stor(sid).unwrap().gpu_lost);
    let _ = coh.gpu_wrote_areas_ep(tid, &[LEVEL0], 1, 5);
    assert!(!coh.stor(sid).unwrap().gpu_lost);
    assert_eq!((coh.test_slot_part(sid, 4, 0).unwrap().0, coh.test_slot_part(sid, 2, 0).unwrap().0), (PartState::Gpu, PartState::Stale));
    coh.assert_invariants();
}

/// What cannot be told apart counts as the whole texture: no such level or slice, and the depths of a volume.
#[test]
fn an_area_that_cannot_be_told_is_the_whole_texture() {
    let va = 0x7_9600_0000u64;
    let (lay, ta) = slices_layout(va, 4);
    for a in [CohArea { levels: 1 << 9, slice: 0, slices: 1 }, CohArea { levels: 1, slice: 9, slices: 1 }, CohArea::default()] {
        let (mut coh, tid, _) = all_both(lay, ta.clone());
        assert_eq!(coh.gpu_wrote_areas_ep(tid, &[LEVEL0, a], 1, 5).len(), 32, "{a:?}");
    }
    let mut vol = ta.clone();
    vol.d3 = 1;
    let (mut coh, tid, _) = all_both(lay, vol);
    assert_eq!(coh.gpu_wrote_areas_ep(tid, &[LEVEL0], 1, 5).len(), 16, "level 0 of every depth, not level 1");
}

/// The write-backs in front of a command that reads the memory by address, for a texture drawn in the same batch.
#[test]
fn the_export_in_a_batch_takes_only_what_was_drawn() {
    let va = 0x7_9600_0000u64;
    let (lay, ta) = slices_layout(va, 2);
    let (mut coh, tid, _) = all_both(lay, ta);
    let got = |coh: &mut Coherence, areas: &[CohArea], lo, hi| -> Vec<(u32, u32)> {
        coh.jobs_range_area(tid, areas, va + lo, va + hi, true).iter().map(|j| (u32::from(j.level), u32::from(j.slice))).collect()
    };
    assert_eq!(got(&mut coh, &[], 0, 4 * MEM_PAGE), [(0, 0), (1, 0), (0, 1), (1, 1)]);
    assert_eq!(got(&mut coh, &[LEVEL0], 0, 4 * MEM_PAGE), [(0, 0)]);
    assert_eq!(got(&mut coh, &[LEVEL0], MEM_PAGE, 4 * MEM_PAGE), []);
}

/// Undrawn write-backs are counted once each, with place, level and frame; those that an activation causes are counted on
/// their own, and drawn bytes are not counted at all.
#[test]
fn undrawn_write_backs_are_counted() {
    let va = 0x7_9600_0000u64;
    let (lay, ta) = layout_of_7_mips_and_tex_all(va);
    let (mut coh, tid, _) = all_both(lay, ta);
    let _ = coh.undrawn_frame(77);
    let _ = coh.gpu_wrote_areas_ep(tid, &[LEVEL0], 1, 5);
    assert!(written_back(&mut coh, va, 2, true).is_empty());
    assert!(written_back(&mut coh, va, 2, true).is_empty());
    assert_eq!(written_back(&mut coh, va, 4, true), [(0, 0)]);
    for _ in 0..2 { coh.undrawn_raw_read(903, 0, 16384); }
    let u = coh.undrawn_frame(78);
    assert_eq!((u.n, u.bytes), ([1, 1, 0, 0], [16384, 16384, 0, 0]));
    assert_eq!((u.nnamed, u.named[0].va, u.named[0].levels, u.named[0].frame, u.named[0].handle), (2, va + 2 * MEM_PAGE, 2, 77, 3301));
    // Activated: every part is the texture's, drawn or not.
    let (lay, ta) = layout_of_7_mips_and_tex_all(va);
    let (mut coh, tid, sid) = all_both(lay, ta);
    let _ = coh.undrawn_frame(78);
    for si in 0..8 { for p in 0..4 { coh.set_part_state(sid, si, p, PartState::Stale); } }
    let _ = coh.current_begin(sid, true);
    let _ = coh.current_finish(sid, PartState::Gpu, &[]);
    let _ = coh.gpu_wrote_areas_ep(tid, &[LEVEL0], 1, 6);
    assert_eq!(written_back(&mut coh, va, 4, false), [(0, 0)]);
    assert_eq!(coh.undrawn_frame(79).n, [0, 0, 0, 0]);
    assert_eq!(written_back(&mut coh, va, 2, false), [(1, 0)]);
    assert_eq!(coh.undrawn_frame(80).n, [0, 0, 0, 1]);
}

/// A write by address into a part that a drawn level or slice shares with others: exactly what was not drawn behind it is
/// uploaded before the part goes back to memory.
#[test]
fn a_write_by_address_beside_a_drawn_slice_is_kept() {
    let va = 0x7_9600_0000u64;
    let (mut lay, mut ta) = slices_layout(va, 16);
    // One level, 16 slices of 4 KiB: four in each 16 KiB part.
    let p = &mut ta.plane[0];
    (p.slab, p.levels, p.tail, p.bytes) = (4096, 1, 1, 65536);
    p.level[0] = CohTexLevel { base: 0, bytes: 4096, pitch: 1, w: 32, h: 32, d: 16, ..Default::default() };
    ta.bytes = 65536;
    (lay.bytes, lay.plane_bytes[0], lay.levels, lay.width, lay.height) = (65536, 65536, 1, 32, 32);
    let slice = |s: u32| CohArea { levels: 1, slice: s, slices: 1 };
    let uploads = |coh: &mut Coherence, sid: StorId| -> Vec<u32> {
        let bytes = Box::new([0u8; 16384]);
        match coh.touch_begin_page_ex(900, 0, false, true, false, va, 4, false, true, false, Some(&bytes), None) {
            TouchBeginResult::Readback { items } => {
                let q: Vec<_> = items.iter().map(|i| (i.stor_id, i.slot_idx, i.part as usize, i.lo, i.hi, i.has_merge)).collect();
                let mut v: Vec<u32> = coh.touch_readback_jobs(None, &q, false).iter().filter(|j| j.to_title == 0).map(|j| u32::from(j.slice)).collect();
                v.sort_unstable(); v.dedup(); v
            }
            r => panic!("{r:?}, state {:?}", coh.test_slot_part(sid, 0, 0)),
        }
    };
    // The write covers slices 1 and 2 at position 10. Drawn: 0 before it; then what each case says.
    for (later, marks, want) in [
        (&[][..], &[][..], vec![1u32, 2]),
        (&[slice(3)][..], &[][..], vec![1, 2]),            // the same list draws another slice behind it
        (&[slice(2)][..], &[][..], vec![1]),
        (&[CohArea::default()][..], &[][..], vec![]),      // all of it
        (&[][..], &[(slice(1), 11u64)][..], vec![2]),      // a later list
        (&[][..], &[(slice(1), 9u64)][..], vec![1, 2]),    // an earlier one
        (&[][..], &[(CohArea { levels: 0, slice: 0, slices: 0 }, 11u64)][..], vec![]),
    ] {
        for told_late in [false, true] {   // the write waits behind a fence and is told when the draws have been
            let (mut coh, tid, sid) = all_both(lay, ta.clone());
            let _ = coh.gpu_wrote_areas_ep(tid, &[slice(0)], 1, 5);
            let later: Vec<CohWrote> = later.iter().map(|&area| CohWrote { tex: tid, area }).collect();
            if !told_late { let _ = coh.raw_wrote_page(900, 4096, 12288, 10, 10, &later); }
            for &(a, at) in marks { let _ = coh.gpu_wrote_areas_ep(tid, if a == CohArea::default() { &[] } else { std::slice::from_ref(&a) }, 1, at); }
            if told_late { let _ = coh.raw_wrote_page(900, 4096, 12288, 10, 10, &later); }
            assert_eq!(uploads(&mut coh, sid), want, "later {later:?} marks {marks:?} told_late {told_late}");
            coh.assert_invariants();
        }
    }
}
/// The report of a ticket that has ended is late: a later ticket has brought the part home since. It changes nothing there, and all the
/// same it counts for a part that was not brought home, and so does one of a ticket after the export.
#[test]
fn late_report_of_an_ended_ticket() {
    let mut coh = Coherence::new();
    let (tid, sid, _) = coh.add_ex(layout(SL_VA_A, 2 * PART_BYTES, 256), Some(Box::new(tex_all(2 * PART_BYTES, 256))), H_A, 0, true, &[PA0], false).expect("add");
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Cpu, &[]);
    coh.unpin_stor(sid);
    let _ = coh.sync_begin(&mut Vec::new(), &mut Vec::new());
    coh.handed_done();
    let _ = coh.gpu_wrote_ep(tid, 1, 9);
    assert_eq!((part_state(&coh, sid, 0), part_state(&coh, sid, 1)), (PartState::Gpu, PartState::Gpu));
    let wg = coh.stor(sid).unwrap().write_gen;
    coh.touching += 1;
    coh.touch_readback_done(0, 20, &[(sid, 0, wg)]);   // ticket 20 brought part 0 home
    assert_eq!((part_state(&coh, sid, 0), part_state(&coh, sid, 1)), (PartState::Both, PartState::Gpu));
    let (_, news) = coh.gpu_wrote_ended(tid, &[], 3, 9, 19);
    assert!(news, "part 1 was not brought home");
    assert_eq!((part_state(&coh, sid, 0), part_state(&coh, sid, 1)), (PartState::Both, PartState::Gpu));
    let wg = coh.stor(sid).unwrap().write_gen;
    coh.touching += 1;
    coh.touch_readback_done(1, 21, &[(sid, 0, wg)]);
    let wg = coh.stor(sid).unwrap().write_gen;
    assert!(!coh.gpu_wrote_ended(tid, &[], 3, 9, 19).1, "all of it is home");
    assert_eq!(coh.stor(sid).unwrap().write_gen, wg, "no news, and yet a new generation");
    assert!(coh.gpu_wrote_ended(tid, &[], 3, 9, 20).1);
    assert_eq!((part_state(&coh, sid, 0), part_state(&coh, sid, 1)), (PartState::Gpu, PartState::Both), "20 is after part 0's export and before part 1's");
    assert!(coh.gpu_wrote_ended(tid, &[], 3, 9, 22).1);
    assert_eq!(part_state(&coh, sid, 1), PartState::Gpu, "work after the export counts");
}

/// Outdated texture A ([32 KiB, 48 KiB) of part 2) and B ([40 KiB, 64 KiB)), which the GPU wrote; `shared`: B is SharedLinear.
fn stale_a_gpu_b(shared: bool, on: bool) -> (Coherence, u32, StorId, u32, StorId) { stale_a_gpu_b_ex(shared, on, true) }
/// `synced`: A got its bytes before B made it outdated.
fn stale_a_gpu_b_ex(shared: bool, on: bool, synced: bool) -> (Coherence, u32, StorId, u32, StorId) {
    let mut coh = Coherence::new();
    coh.set_stale_store(on);
    let (tid_a, sid_a, _) = coh
        .add_ex(layout(SL_VA_A, 48 * 1024, 256), Some(Box::new(tex_all(48 * 1024, 256))), H_A, 0, true, &[PA0], false)
        .expect("add A");
    let _ = coh.current_begin(sid_a, false);
    let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
    coh.unpin_stor(sid_a);
    if synced { let _ = sync_now(&mut coh); }
    let (tid_b, sid_b, _) = coh
        .add_ex(layout(SL_VA_A + 40 * 1024, 24 * 1024, 256), Some(Box::new(tex_all(24 * 1024, 256))), H_N, 0, true, &[PA0], shared)
        .expect("add B");
    // As tex_store.c current(): an up-to-date A is brought home first, its part is busy meanwhile and free again after it.
    let CurrentBeginResult::Ready { olds, .. } = coh.current_begin(sid_b, false) else { panic!("nobody is busy yet") };
    let olds: Vec<(StorId, u32, u8)> = olds.iter().map(|o| (o.stor_id, o.slot_idx, o.part)).collect();
    assert_eq!(olds, if synced { vec![(sid_a, 0, 2)] } else { Vec::new() });
    if synced { assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::WaitTurn), "a store while B is made current"); }
    let _ = coh.current_finish(sid_b, PartState::Cpu, &olds);
    coh.unpin_stor(sid_b);
    let _ = sync_now(&mut coh);
    let _ = coh.gpu_wrote_ep(tid_b, 1, 80);
    assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Stale, PartState::Gpu));
    (coh, tid_a, sid_a, tid_b, sid_b)
}
/// A store by hand of `n` bytes at `at` of part 2.
fn stale_store_at(coh: &mut Coherence, at: u64, n: u32) -> TouchBeginResult {
    let pb = Box::new([0x11u8; 16384]);
    coh.touch_begin_page_ex(PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + at, n, true, true, false, Some(&pb), None)
}
/// One sync as tex_store.c does it: (A's whole parts, A's merge parts, the upload jobs of the merges).
fn stale_sync(coh: &mut Coherence, sid_a: StorId, between: impl FnOnce(&mut Coherence)) -> (u8, u8, Vec<(u32, u16, u64, u64)>) {
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let stamp = coh.sync_begin(&mut ch, &mut mk);
    let mut mk2 = Vec::new();
    coh.confirm_marks(&mut ch, 0, SettleWhen::Sync, stamp, &mut mk2);
    let (parts, merges) = ch.iter().filter(|c| c.stor_id == sid_a).fold((0, 0), |a, c| (a.0 | c.parts, a.1 | c.merges));
    if merges != 0 && part_state(coh, sid_a, 2) == PartState::Stale { assert!(mk.iter().any(|m| m.page == PA0 && m.part == 2 && m.right & MEM_W == 0), "a store under way is waited for"); }
    between(coh);
    let pb = Box::new([0x22u8; 16384]);
    let jobs = if merges & 4 == 0 { Vec::new() } else { coh.diff_merge_jobs(sid_a, 0, 2, &pb, false) };
    coh.handed_done();
    (parts, merges, jobs.iter().map(|j| (j.texture, j.to_title, j.va, j.va + j.bytes)).collect())
}

/// A CPU store into an outdated texture A that shares bytes with B, whose newest bytes the GPU has. The store touches
/// nothing of B. With STALE_STORE off it waits for B's writer or for B's way home, in every picture. On: it is done at
/// once, B stays claimed and protected, and A gets the stored bytes at the next sync.
#[test]
fn stale_alias_store_does_not_wait() {
    for shared in [true, false] {
        // Off: waits.
        let (mut coh, _, _, _, sid_b) = stale_a_gpu_b(shared, false);
        match stale_store_at(&mut coh, 16, 16) {
            TouchBeginResult::SharedWait { items, readers: false } if shared => assert_eq!(items[0].stor_id, sid_b),
            TouchBeginResult::Readback { items } if !shared => assert_eq!(items[0].stor_id, sid_b),
            other => panic!("the old rule waits for B: {other:?}"),
        }
        assert_eq!(coh.stale_stats()[STORE_WAIT_STALE], 1);

        // On: doesn't, picture after picture.
        let (mut coh, _, sid_a, tid_b, sid_b) = stale_a_gpu_b(shared, true);
        let own = SL_VA_A + 2 * PART_BYTES;
        for turn in 0..3u64 {
            assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
            assert_eq!((part_state(&coh, sid_a, 2), part_state(&coh, sid_b, 2)), (PartState::Stale, PartState::Gpu));
            assert_eq!(coh.right_for(PA0, 2) & MEM_W, 0, "no store reaches B unseen");
            // A store between the sync's look and its jobs keeps its own turn.
            let (parts, merges, jobs) = stale_sync(&mut coh, sid_a, |c| {
                assert!(matches!(stale_store_at(c, 4096, 8), TouchBeginResult::ByHand));
            });
            assert_eq!((parts, merges), (0, 4), "only the stored bytes, not the part");
            assert!(jobs.iter().any(|j| j.2 <= own + 16 && own + 32 <= j.3), "the store is in A's texture: {jobs:?}");
            assert!(jobs.iter().all(|j| j.0 == H_A && j.1 == 0 && j.3 <= own + 4096), "{jobs:?}");
            let (_, merges, jobs) = stale_sync(&mut coh, sid_a, |_| {});
            assert_eq!(merges, 4);
            assert!(jobs.iter().any(|j| j.2 <= own + 4096 && own + 4104 <= j.3), "the late store is not lost: {jobs:?}");
            let (parts, merges, _) = stale_sync(&mut coh, sid_a, |_| {});
            assert_eq!((parts, merges), (0, 0), "nothing twice");
            let _ = coh.gpu_wrote_ep(tid_b, 1, 81 + turn);
            coh.assert_invariants();
        }
        assert_eq!(coh.stale_stats()[STALE_LEFT], 6);
        assert_eq!(coh.stale_stats()[STORE_WAIT_NO_HAND..], [0; STALE_NSTATS - STORE_WAIT_NO_HAND]);

        // Still a wait: B's own bytes, and a store that may not be done by hand.
        assert!(!matches!(stale_store_at(&mut coh, 9 * 1024, 16), TouchBeginResult::ByHand | TouchBeginResult::Done { .. }));
        let (mut coh, _, _, _, _) = stale_a_gpu_b(shared, true);
        let r = coh.touch_begin_page_ex(PA0, 2, true, true, true, SL_VA_A + 2 * PART_BYTES + 16, 16, false, true, false, None, None);
        assert!(!matches!(r, TouchBeginResult::ByHand | TouchBeginResult::Done { .. }), "{r:?}");
    }
}

/// The ways an owed store ends other than by its own upload: none loses it.
#[test]
fn stale_alias_store_is_never_lost() {
    // B's bytes are home at the sync: A is uploaded whole.
    let (mut coh, _, sid_a, _, sid_b) = stale_a_gpu_b(true, true);
    assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
    coh.set_part_state(sid_b, 0, 2, PartState::Both);
    let (parts, merges, _) = stale_sync(&mut coh, sid_a, |_| {});
    assert_eq!((parts & 4, merges & 4), (4, 0));
    assert_eq!(coh.stale_stats()[STALE_WHOLE], 1);

    // The GPU claims A before a sync saw the store: the claim stands, and the store goes on top.
    let (mut coh, tid_a, sid_a, _, _) = stale_a_gpu_b(true, true);
    assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
    let _ = coh.gpu_wrote_ep(tid_a, 1, 90);
    assert_eq!(part_state(&coh, sid_a, 2), PartState::Gpu);
    let own = SL_VA_A + 2 * PART_BYTES;
    let (parts, merges, jobs) = stale_sync(&mut coh, sid_a, |_| {});
    assert_eq!((parts, merges), (0, 4));
    assert!(jobs.iter().any(|j| j.2 <= own + 16 && own + 32 <= j.3), "{jobs:?}");

    // The GPU claims A between the sync's look and its jobs: the upload still goes out.
    let (mut coh, tid_a, sid_a, _, _) = stale_a_gpu_b(true, true);
    assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
    let (_, merges, jobs) = stale_sync(&mut coh, sid_a, |c| { let _ = c.gpu_wrote_ep(tid_a, 1, 90); });
    assert!(merges == 4 && !jobs.is_empty());

    // More separate ranges than are kept: the next store waits.
    let (mut coh, _, _, _, _) = stale_a_gpu_b(true, true);
    for k in 0..32 { assert!(matches!(stale_store_at(&mut coh, k * 64, 4), TouchBeginResult::ByHand)); }
    assert!(matches!(stale_store_at(&mut coh, 0, 4), TouchBeginResult::ByHand), "one that is known already has room");
    assert!(matches!(stale_store_at(&mut coh, 32 * 64, 4), TouchBeginResult::SharedWait { readers: false, .. }));
}

/// A became outdated before its first upload, or a command wrote into it by address since: its texture lacks more than
/// the store. The next store brings all of A but B's bytes; the one after that only itself.
#[test]
fn stale_alias_store_brings_what_was_never_uploaded() {
    let own = SL_VA_A + 2 * PART_BYTES;
    let has = |jobs: &[(u32, u16, u64, u64)], lo: u64, hi: u64| jobs.iter().any(|j| j.2 <= own + lo && own + hi <= j.3);
    for shared in [true, false] {
        let (mut coh, _, sid_a, _, _) = stale_a_gpu_b_ex(shared, true, false);
        assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
        let (_, _, jobs) = stale_sync(&mut coh, sid_a, |_| {});
        assert!(has(&jobs, 0, 8 * 1024), "all of A in front of B: {jobs:?}");
        assert!(jobs.iter().all(|j| j.3 <= own + 8 * 1024), "nothing of B: {jobs:?}");
        assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
        let (_, _, jobs) = stale_sync(&mut coh, sid_a, |_| {});
        assert!(has(&jobs, 16, 32) && !has(&jobs, 0, 8 * 1024), "{jobs:?}");
        let off = 2 * PART_BYTES;
        let _ = coh.invalidate_raw_write_page_ep(PA0, off + 4096, off + 4100, 95);
        assert!(matches!(stale_store_at(&mut coh, 16, 16), TouchBeginResult::ByHand));
        let (_, _, jobs) = stale_sync(&mut coh, sid_a, |_| {});
        assert!(has(&jobs, 0, 8 * 1024), "the write by address too: {jobs:?}");
        coh.assert_invariants();
    }
}

/// One page of 64 rows of 1 KiB and three textures that share bytes: S rows 0..48, G rows 40..64, T rows 34..36 (inside S).
/// The GPU writes whole textures, at once; its report comes at once or later (then the CPU leaves that texture alone, as a game
/// does before its fence). Every value is new, so an old one shows.
struct Over3 {
    coh: Coherence, rng: u64, next: u32, epoch: u64,
    mem: [u32; 64], newest: [u32; 64], by_cpu: [bool; 64],
    twin: [[u32; 64]; 3], tids: [u32; 3], sids: [StorId; 3],
    /// CPU stores into the part since the last sync, and no GPU report since.
    fresh: [[bool; 4]; 3],
    late: Option<(usize, u64)>,
    checked: u64,
}
const OVER3: [(usize, usize); 3] = [(0, 48), (40, 64), (34, 36)];
const OVER3_H: [u32; 3] = [H_A, H_N, H_B];
impl Over3 {
    fn rnd(&mut self, n: u64) -> u64 {
        self.rng ^= self.rng << 13; self.rng ^= self.rng >> 7; self.rng ^= self.rng << 17;
        self.rng % n
    }
    fn new(seed: u64, shared: bool, on: bool) -> Self {
        let mut coh = Coherence::new();
        coh.set_stale_store(on);
        coh.set_sl_keep_on_write(u32::MAX);   // G stays shared
        let (mut tids, mut sids) = ([0u32; 3], [StorId::INVALID; 3]);
        for (k, &(lo, hi)) in OVER3.iter().enumerate() {
            let bytes = (hi - lo) as u64 * 1024;
            let (tid, sid, _) = coh
                .add_ex(layout(SL_VA_A + lo as u64 * 1024, bytes, 256), Some(Box::new(tex_all(bytes, 256))), OVER3_H[k], 0, true, &[PA0], shared && k == 1)
                .expect("add");
            let _ = coh.current_begin(sid, false);
            let _ = coh.current_finish(sid, PartState::Cpu, &[]);
            coh.unpin_stor(sid);
            tids[k] = tid;
            sids[k] = sid;
        }
        let mut s = Over3 {
            coh, rng: seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1, next: 0, epoch: 0, mem: [0; 64], newest: [0; 64], by_cpu: [true; 64],
            twin: [[0; 64]; 3], tids, sids, fresh: [[false; 4]; 3], late: None, checked: 0,
        };
        for c in 0..64 { let v = s.val(); s.mem[c] = v; s.newest[c] = v; }
        s.sync();
        s
    }
    fn val(&mut self) -> u32 { self.next += 1; self.next }
    fn sl(&self, k: usize) -> bool { self.coh.is_shared_linear(self.tids[k]) }
    fn state(&self, k: usize, part: usize) -> PartState { part_state(&self.coh, self.sids[k], part) }
    fn part_bytes(&self, part: usize) -> Box<[u8; 16384]> {
        let mut b = Box::new([0u8; 16384]);
        for k in 0..16 { b[k * 1024..k * 1024 + 4].copy_from_slice(&self.mem[part * 16 + k].to_le_bytes()); }
        b
    }
    /// (texture, to memory, first byte, end) in order.
    fn run(&mut self, jobs: Vec<(u32, bool, u64, u64)>) {
        for (h, home, lo, hi) in jobs {
            let k = OVER3_H.iter().position(|&x| x == h).unwrap();
            if self.sl(k) { continue; }
            let (a, b) = (((lo - SL_VA_A) / 1024) as usize, (hi - SL_VA_A).div_ceil(1024) as usize);
            for c in a.max(OVER3[k].0)..b.min(OVER3[k].1) {
                if home { self.mem[c] = self.twin[k][c]; } else { self.twin[k][c] = self.mem[c]; }
            }
        }
    }
    fn sync(&mut self) {
        let (mut ch, mut mk) = (Vec::new(), Vec::new());
        let stamp = self.coh.sync_begin(&mut ch, &mut mk);
        let mut from = 0usize;
        while from < ch.len() {
            let end = ch.len();
            let mut mk2 = Vec::new();
            self.coh.confirm_marks(&mut ch, from, SettleWhen::Sync, stamp, &mut mk2);
            from = end;
        }
        for c in &ch {
            let k = self.sids.iter().position(|&x| x == c.stor_id).unwrap();
            for p in 0..4usize {
                if c.merges & (1u8 << p) != 0 {
                    let pb = self.part_bytes(p);
                    let jobs = self.coh.diff_merge_jobs(c.stor_id, c.slot_idx, p, &pb, false);
                    self.run(jobs.iter().map(|j| (j.texture, j.to_title != 0, j.va, j.va + j.bytes)).collect());
                }
                if c.parts & (1u8 << p) != 0 {
                    let va = SL_VA_A + OVER3[k].0 as u64 * 1024;
                    self.run(vec![(OVER3_H[k], false, va + c.span_lo[p], va + c.span_hi[p])]);
                }
            }
        }
        self.coh.handed_done();
        let _ = self.coh.raw_tidy(self.epoch, self.epoch);
        // Whoever was stored into has everything the CPU wrote last.
        for k in 0..3 {
            for p in 0..4usize {
                if !std::mem::take(&mut self.fresh[k][p]) || self.sl(k) { continue; }
                for c in OVER3[k].0.max(p * 16)..OVER3[k].1.min(p * 16 + 16) {
                    if !self.by_cpu[c] { continue; }
                    assert_eq!(self.twin[k][c], self.newest[c], "texture {k} row {c} after a sync, {:?}", self.state(k, p));
                    self.checked += 1;
                }
            }
        }
    }
    fn report(&mut self, k: usize, tag: u8, epoch: u64) {
        let _ = self.coh.gpu_wrote_ep(self.tids[k], tag, epoch);
        self.fresh = [[false; 4]; 3];
        // What only a texture had that is outdated now is gone, for the guest too: it reuses the bytes.
        for c in 0..64 {
            if self.mem[c] == self.newest[c] { continue; }
            let kept = (0..3).any(|u| (OVER3[u].0..OVER3[u].1).contains(&c) && self.state(u, c / 16) == PartState::Gpu && self.twin[u][c] == self.newest[c]);
            if !kept { self.newest[c] = self.mem[c]; self.by_cpu[c] = false; }
        }
    }
    fn report_late(&mut self) { if let Some((k, e)) = self.late.take() { self.report(k, 3, e); } }
    fn gpu_write(&mut self) {
        self.report_late();
        self.sync();
        let k = [0usize, 1, 1, 1, 2][self.rnd(5) as usize];
        let (lo, hi) = OVER3[k];
        for c in lo..hi {
            let v = self.val();
            self.newest[c] = v;
            self.by_cpu[c] = false;
            if self.sl(k) { self.mem[c] = v; } else { self.twin[k][c] = v; }
        }
        self.epoch += 1;
        let whole = (lo / 16..=(hi - 1) / 16).all(|p| matches!(self.state(k, p), PartState::Both | PartState::Gpu));
        if whole && self.rnd(2) == 0 { self.late = Some((k, self.epoch)); } else { self.report(k, 1, self.epoch); }
    }
    fn cpu(&mut self, write: bool) {
        let c = if self.rnd(2) == 0 { 32 + self.rnd(16) as usize } else { self.rnd(64) as usize };
        if self.late.is_some_and(|(k, _)| (OVER3[k].0..OVER3[k].1).contains(&c)) { return; }
        let (part, by_hand) = (c / 16, self.rnd(4) != 0);
        let need = if write { MEM_W } else { MEM_R };
        let mut open = self.coh.right_for(PA0, part) & need != 0;
        for turn in 0..16 {
            if open { break; }
            let pb = self.part_bytes(part);
            let n = if write { 1024 } else { 4 };
            match self.coh.touch_begin_page_ex(PA0, part, write, turn == 0, true, SL_VA_A + c as u64 * 1024, n, by_hand, true, false, Some(&pb), None) {
                TouchBeginResult::Done { .. } | TouchBeginResult::ByHand => open = true,
                TouchBeginResult::SharedWait { items, readers } => { assert!(host_shared_wait(&mut self.coh, &items, readers).is_empty(), "G stays shared"); }
                TouchBeginResult::Readback { items } => {
                    let v: Vec<_> = items.iter().map(|i| (i.stor_id, i.slot_idx, i.part as usize, i.lo, i.hi, i.has_merge)).collect();
                    let jobs = self.coh.touch_readback_jobs(Some(&pb), &v, false);
                    self.run(jobs.iter().map(|j| (j.texture, j.to_title != 0, j.va, j.va + j.bytes)).collect());
                    let done: Vec<_> = items.iter().map(|i| (i.stor_id, i.slot_idx, i.part as usize, i.write_gen)).collect();
                    self.coh.touch_readback_done_parts(0, &done);
                }
                other => panic!("{other:?}"),
            }
        }
        assert!(open, "the access never ends");
        if !write { assert_eq!(self.mem[c], self.newest[c], "the CPU reads an old row {c}"); return; }
        let v = self.val();
        self.mem[c] = v;
        self.newest[c] = v;
        self.by_cpu[c] = true;
        for k in 0..3 { if (OVER3[k].0..OVER3[k].1).contains(&c) { self.fresh[k][part] = true; } }
    }
}

/// Random orders of GPU writes, late reports, CPU reads and stores, and syncs over three textures that share bytes: the CPU never
/// reads old bytes, and a texture that was stored into has, after the next sync, all the CPU wrote last. Both ways of the switch.
#[test]
fn stale_alias_random_orders() {
    for (shared, on) in [(true, true), (false, true), (true, false), (false, false)] {
        let (mut left, mut waited, mut checked) = (0u64, 0u64, 0u64);
        for seed in 1..=2000u64 {
            let mut s = Over3::new(seed, shared, on);
            for _ in 0..200 {
                match s.rnd(100) {
                    0..=14 => s.gpu_write(),
                    15..=24 => s.report_late(),
                    25..=39 => s.sync(),
                    40..=54 => s.cpu(false),
                    _ => s.cpu(true),
                }
            }
            s.coh.assert_invariants();
            left += s.coh.stale_stats()[STALE_LEFT];
            waited += s.coh.stale_stats()[STORE_WAIT_STALE];
            checked += s.checked;
        }
        eprintln!("[stale_alias] shared={shared} on={on}: {left} stores left, {waited} waited beside an outdated texture, {checked} rows checked");
        assert!(checked > 10_000);
        if on { assert!(left > 1000); } else { assert!(left == 0 && waited > 1000); }
    }
}
