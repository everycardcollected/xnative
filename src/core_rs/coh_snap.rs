// Compact hashers, inline holder lists, and the 16 KiB snapshots and byte diff with which `Coherence` uploads only the
// bytes of a page that the CPU changed.

use std::collections::{HashMap, HashSet};
use std::hash::{BuildHasher, Hasher};

use super::coherence::{Coherence, PartState, Representation, StorId, PT_MERGE_COALESCED, PT_MERGE_RUNS_SAVED};

/// Diff runs of a coalescible merge at most this many bytes apart are uploaded as one range.
pub const MERGE_COALESCE_GAP: u64 = 2048;
/// More runs than this after gap merging become one `[first.lo, last.hi)` range.
pub const MERGE_COALESCE_MAX_RUNS: usize = 4;

/// Coalesces sorted, disjoint `[lo, hi)` runs in place: runs at most `gap` bytes apart merge; if more than `max_runs` are
/// left, all become one. Every endpoint is an input endpoint, which keeps element alignment and the span bound. Returns
/// the number of runs removed.
pub fn coalesce_runs(ranges: &mut Vec<(u64, u64)>, gap: u64, max_runs: usize) -> usize {
    let before = ranges.len();
    if before <= 1 { return 0; }
    let mut w = 0usize;
    for r in 1..before {
        let (lo, hi) = ranges[r];
        if lo.saturating_sub(ranges[w].1) <= gap {
            ranges[w].1 = ranges[w].1.max(hi);
        } else {
            w += 1;
            ranges[w] = (lo, hi);
        }
    }
    ranges.truncate(w + 1);
    if ranges.len() > max_runs.max(1) {
        let span = (ranges[0].0, ranges[ranges.len() - 1].1);
        ranges.clear();
        ranges.push(span);
    }
    before - ranges.len()
}

#[derive(Default, Clone)]
pub(super) struct FastBuildHasher;

pub(super) struct FastHasher {
    state: u64,
}

impl BuildHasher for FastBuildHasher {
    type Hasher = FastHasher;
    #[inline]
    fn build_hasher(&self) -> Self::Hasher { FastHasher { state: 0 } }
}

impl Hasher for FastHasher {
    #[inline]
    fn finish(&self) -> u64 { self.state }
    #[inline]
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.state = (self.state.rotate_left(5) ^ (b as u64)).wrapping_mul(0x517cc1b727220a95);
        }
    }
    #[inline]
    fn write_u8(&mut self, i: u8) { self.write_u32(u32::from(i)); }
    #[inline]
    fn write_u16(&mut self, i: u16) { self.write_u32(u32::from(i)); }
    #[inline]
    fn write_u32(&mut self, i: u32) {
        self.state = (self.state.rotate_left(5) ^ (i as u64)).wrapping_mul(0x517cc1b727220a95);
    }
    #[inline]
    fn write_u64(&mut self, i: u64) {
        self.state = (self.state.rotate_left(5) ^ (i ^ (i >> 16))).wrapping_mul(0x517cc1b727220a95);
    }
}

pub(super) type FastMap<K, V> = HashMap<K, V, FastBuildHasher>;
pub(super) type FastSet<K> = HashSet<K, FastBuildHasher>;

pub(super) enum SmallHolders {
    Stack { buf: [(StorId, u32); 16], len: usize },
    Heap(Vec<(StorId, u32)>),
}

impl SmallHolders {
    #[inline]
    pub(super) fn empty() -> Self { SmallHolders::Stack { buf: [(StorId::INVALID, 0); 16], len: 0 } }

    #[inline]
    pub(super) fn from_slice(src: &[(StorId, u32)]) -> Self {
        if src.len() <= 16 {
            let mut buf = [(StorId::INVALID, 0u32); 16];
            buf[..src.len()].copy_from_slice(src);
            SmallHolders::Stack { buf, len: src.len() }
        } else {
            SmallHolders::Heap(src.to_vec())
        }
    }

    #[inline]
    pub(super) fn as_slice(&self) -> &[(StorId, u32)] {
        match self {
            SmallHolders::Stack { buf, len } => &buf[..*len],
            SmallHolders::Heap(v) => v.as_slice(),
        }
    }
}

/// Pool of 16 KiB snapshots, allocated on demand (index 0 = none).
pub(super) struct SnapPool {
    bufs: Vec<Option<Box<[u8; 16384]>>>,
    free: Vec<u32>,
}

impl SnapPool {
    pub(super) fn new() -> Self { Self { bufs: vec![None], free: Vec::new() } }

    pub(super) fn take(&mut self, bytes: &[u8; 16384]) -> u32 {
        if let Some(idx) = self.free.pop() {
            let slot = &mut self.bufs[idx as usize];
            if let Some(b) = slot.as_mut() {
                b.copy_from_slice(bytes);
            } else {
                *slot = Some(Box::new(*bytes));
            }
            idx
        } else {
            let idx = self.bufs.len() as u32;
            self.bufs.push(Some(Box::new(*bytes)));
            idx
        }
    }

    #[inline]
    pub(super) fn get(&self, idx: u32) -> Option<&[u8; 16384]> {
        if idx == 0 { return None; }
        self.bufs.get(idx as usize).and_then(|o| o.as_deref())
    }

    /// Frees the slot's buffer and recycles its index; `take` allocates again.
    #[inline]
    pub(super) fn drop_slot(&mut self, idx: &mut u32) {
        if *idx != 0 {
            if let Some(slot) = self.bufs.get_mut(*idx as usize) { *slot = None; }
            self.free.push(*idx);
            *idx = 0;
        }
    }

    #[cfg(test)]
    fn resident(&self) -> usize { self.bufs.iter().filter(|b| b.is_some()).count() }
}

#[cfg(test)]
mod snap_pool_tests {
    use super::SnapPool;

    #[test]
    fn drop_slot_frees_and_take_reallocates() {
        let mut p = SnapPool::new();
        let a = [0xa5u8; 16384];
        let b = [0x5au8; 16384];
        let mut i = p.take(&a);
        let mut j = p.take(&b);
        assert!(i != 0 && j != 0 && i != j);
        assert_eq!(p.get(i).unwrap()[..], a[..]);
        assert_eq!(p.resident(), 2);
        let old = i;
        p.drop_slot(&mut i);
        assert_eq!(i, 0);
        assert!(p.get(old).is_none(), "a dropped slot must not keep its buffer");
        assert_eq!(p.resident(), 1);
        p.drop_slot(&mut i); // no effect on 0
        assert_eq!(p.resident(), 1);
        let k = p.take(&b);
        assert_eq!(k, old, "the freed index is reused");
        assert_eq!(p.get(k).unwrap()[..], b[..]);
        assert_eq!(p.get(j).unwrap()[..], b[..]);
        p.drop_slot(&mut j);
        assert!(p.get(0).is_none());
        assert_eq!(p.resident(), 1);
        // Churn never grows past the highest index count, and freed slots hold nothing.
        for _ in 0..1000 {
            let mut t = p.take(&a);
            assert_eq!(p.get(t).unwrap()[..], a[..]);
            p.drop_slot(&mut t);
        }
        assert!(p.bufs.len() <= 3);
        assert_eq!(p.resident(), 1);
    }
}

impl Coherence {
    /// Element-aligned `[lo, hi)` byte ranges in which `(sid, si, part)` differs from its `merge` snapshot, one per
    /// contiguous run of changed elements.
    pub fn diff_merge(
        &mut self,
        sid: StorId,
        si: u32,
        part: usize,
        page_part_bytes: &[u8; 16384],
        drop_merge_after: bool,
    ) -> Vec<(u64, u64)> {
        self.diff_merge_coalesced(sid, si, part, page_part_bytes, drop_merge_after, 0, usize::MAX)
    }

    /// Whether the pending merge of `(sid, si, part)` may be uploaded with gaps closed. That needs a live PrivateTwin
    /// whose merge comes from a CPU-store snapshot of a `Both` part (`merge_coal`), with no GPU write (`Gpu`, `gmerge`):
    /// then unchanged bytes are equal in guest memory and texture, and a gap uploads identical bytes. A GPU writer that
    /// is not marked yet would break this: dynamic UAV writes are marked only when their ticket ends. The caller must
    /// rule it out: no live UAV row and no releasing row (`xn_coh_diff_merge_jobs`).
    pub fn merge_coalesce_ok(&self, sid: StorId, si: u32, part: usize) -> bool {
        if part >= 4 { return false; }
        let Some(st) = self.stor(sid) else { return false };
        if st.removed || st.rep != Representation::PrivateTwin { return false; }
        let Some(sl) = st.slots.get(si as usize) else { return false };
        let bit = 1u8 << part;
        sl.merge[part] != 0 && (sl.merge_coal & bit) != 0 && (sl.gmerge & bit) == 0 && sl.state[part] != PartState::Gpu
    }

    /// The storage's texture ids if `merge_coalesce_ok`, for the caller's UAV and pin check.
    pub fn merge_coalesce_tags(&self, sid: StorId, si: u32, part: usize) -> Option<&[u32]> {
        if !self.merge_coalesce_ok(sid, si, part) { return None; }
        self.stor(sid).map(|st| st.tex_ids.as_slice())
    }

    /// `diff_merge`, then `coalesce_runs(gap, max_runs)`; `gap == 0 && max_runs == usize::MAX` is exact. Counts
    /// `PT_MERGE_COALESCED` and `PT_MERGE_RUNS_SAVED` when runs were removed.
    #[allow(clippy::too_many_arguments)]
    pub fn diff_merge_coalesced(
        &mut self,
        sid: StorId,
        si: u32,
        part: usize,
        page_part_bytes: &[u8; 16384],
        drop_merge_after: bool,
        gap: u64,
        max_runs: usize,
    ) -> Vec<(u64, u64)> {
        let (merge_idx, span_lo, span_hi, at, step) = match self.stor(sid) {
            Some(st) if (si as usize) < st.slots.len() => {
                let sl = &st.slots[si as usize];
                if sl.merge[part] == 0 || sl.page.is_none() { return Vec::new(); }
                (sl.merge[part], sl.span_lo[part], sl.span_hi[part], sl.part_va(part).wrapping_sub(st.layout.va), st.layout.diff_step())
            }
            _ => return Vec::new(),
        };
        let mut ranges = Vec::new();
        if let Some(was) = self.snaps.get(merge_idx).filter(|&w| page_part_bytes != w) {
            let mut i = span_lo.wrapping_sub(at) as usize;
            let end = (span_hi.wrapping_sub(at) as usize).min(16384);
            while i + step <= end {
                if step <= 64 && (i & 7) == 0 && (step <= 8 || (i & (step - 1)) == 0) {
                    while i + 64 <= end && page_part_bytes[i..i + 64] == was[i..i + 64] { i += 64; }
                    if step <= 8 { while i + 8 <= end && page_part_bytes[i..i + 8] == was[i..i + 8] { i += 8; } }
                    if i + step > end { break; }
                }
                if page_part_bytes[i..i + step] != was[i..i + step] {
                    let s0 = i;
                    i += step;
                    while i + step <= end && page_part_bytes[i..i + step] != was[i..i + step] { i += step; }
                    ranges.push((at.wrapping_add(s0 as u64), at.wrapping_add(i as u64)));
                } else {
                    i += step;
                }
            }
        }
        if (gap != 0 || max_runs != usize::MAX) && ranges.len() > 1 {
            let saved = coalesce_runs(&mut ranges, gap, max_runs);
            if saved != 0 {
                self.pt_counts[PT_MERGE_COALESCED] += 1;
                self.pt_counts[PT_MERGE_RUNS_SAVED] += saved as u64;
            }
        }
        if drop_merge_after {
            let mut old_m = self.stor_mut(sid).map(|st| {
                let sl = &mut st.slots[si as usize];
                sl.merge_coal &= !(1u8 << part);
                std::mem::replace(&mut sl.merge[part], 0)
            }).unwrap_or(0);
            self.snaps.drop_slot(&mut old_m);
        }
        ranges
    }
}

#[cfg(test)]
mod coalesce_runs_tests {
    use super::{coalesce_runs, MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS};

    #[test]
    fn gap_merge_then_collapse() {
        // gap 0 never merges disjoint runs (the diff never emits touching runs).
        let mut r = vec![(0u64, 4u64), (8, 12), (100, 104)];
        assert_eq!(coalesce_runs(&mut r, 0, usize::MAX), 0);
        assert_eq!(r, vec![(0, 4), (8, 12), (100, 104)]);
        // runs within the gap merge; a run past it starts a new one.
        let mut r = vec![(0u64, 4u64), (8, 12), (2061, 2065), (6000, 6004)];
        assert_eq!(coalesce_runs(&mut r, MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS), 1);
        assert_eq!(r, vec![(0, 12), (2061, 2065), (6000, 6004)]);
        // exactly `gap` bytes apart merges; `gap + 1` does not.
        let mut r = vec![(0u64, 4u64), (4 + 2048, 4 + 2052), (4 + 2052 + 2049, 4 + 2052 + 2053)];
        assert_eq!(coalesce_runs(&mut r, 2048, usize::MAX), 1);
        assert_eq!(r, vec![(0, 2056), (4105, 4109)]);
        // more than max_runs left after gap merging: one [first.lo, last.hi) range.
        let mut r: Vec<(u64, u64)> = (0..6u64).map(|i| (i * 3000, i * 3000 + 4)).collect();
        assert_eq!(coalesce_runs(&mut r, MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS), 5);
        assert_eq!(r, vec![(0, 15004)]);
        // exactly max_runs stays.
        let mut r: Vec<(u64, u64)> = (0..4u64).map(|i| (i * 3000, i * 3000 + 4)).collect();
        assert_eq!(coalesce_runs(&mut r, MERGE_COALESCE_GAP, MERGE_COALESCE_MAX_RUNS), 0);
        assert_eq!(r.len(), 4);
        // empty / single are untouched.
        let mut e: Vec<(u64, u64)> = Vec::new();
        assert_eq!(coalesce_runs(&mut e, 2048, 1), 0);
        let mut s = vec![(16u64, 32u64)];
        assert_eq!(coalesce_runs(&mut s, 2048, 1), 0);
        assert_eq!(s, vec![(16, 32)]);
    }
}
