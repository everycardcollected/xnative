// The table of descriptor rows: one row per (surface, view content), with atomic side tables for reads without a lock.
// Generations grow and are never zero. A row is used again only after `exec_row_freed`.

use std::collections::HashMap;
use std::hash::{BuildHasher, Hasher};
use std::sync::atomic::{AtomicU32, AtomicU64, AtomicU8, Ordering};
use std::sync::Arc;

use crate::core::ids::{next_nonzero_gen, RowId, TexId};

#[derive(Default, Clone)]
struct RowFastBuildHasher;

struct RowFastHasher {
    state: u64,
}

impl BuildHasher for RowFastBuildHasher {
    type Hasher = RowFastHasher;
    #[inline]
    fn build_hasher(&self) -> Self::Hasher {
        RowFastHasher { state: 0 }
    }
}

impl Hasher for RowFastHasher {
    #[inline]
    fn finish(&self) -> u64 {
        self.state
    }
    #[inline]
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.state =
                (self.state.rotate_left(5) ^ (b as u64)).wrapping_mul(0x517cc1b727220a95);
        }
    }
    #[inline]
    fn write_u8(&mut self, i: u8) {
        self.state = (self.state.rotate_left(5) ^ (i as u64)).wrapping_mul(0x517cc1b727220a95);
    }
    #[inline]
    fn write_u16(&mut self, i: u16) {
        self.state = (self.state.rotate_left(5) ^ (i as u64)).wrapping_mul(0x517cc1b727220a95);
    }
    #[inline]
    fn write_u32(&mut self, i: u32) {
        self.state = (self.state.rotate_left(5) ^ (i as u64)).wrapping_mul(0x517cc1b727220a95);
    }
    #[inline]
    fn write_u64(&mut self, i: u64) {
        let x = i ^ (i >> 16);
        self.state = (self.state.rotate_left(5) ^ x).wrapping_mul(0x517cc1b727220a95);
    }
}

type RowInternMap = HashMap<RowViewKey, RowId, RowFastBuildHasher>;

/// What makes a shader-visible view row unique: surface, format, view type, mip and slice range, stencil, UAV, and words
/// 1 and 3 of the T# (component swizzle included).
#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub struct RowViewKey {
    pub tex: TexId,
    pub format: u32,
    pub view_type: u32,
    pub base_level: u16,
    pub levels: u16,
    pub base_slice: u16,
    pub slices: u16,
    pub is_stencil: bool,
    pub is_uav: bool,
    pub word1: u32,
    pub word3: u32,
    /// 0: the view's shared row. Else a number that no other row ever has: a second row of the same view, for one slot
    /// (`ResourceAuthority::sibling_row`).
    pub own: u32,
}

/// The levels and slices of a view: level + 1 | first slice << 8 | slices << 32. 0: more than one level or none, or no slices.
fn uav_area_pack(key: &RowViewKey) -> u64 {
    if key.levels != 1 || key.base_level > 31 || key.slices == 0 { return 0; }
    u64::from(key.base_level) + 1 | u64::from(key.base_slice) << 8 | u64::from(key.slices) << 32
}

/// Rows the atomic side tables cover. Higher ones use the `gfx` mutex.
pub const LOCKFREE_ROW_CAP: usize = 262_144;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum RowState {
    Free,
    Bound {
        tex: TexId,
        is_uav: bool,
        refs: u32,
        key: RowViewKey,
    },
    /// No descriptor uses it any more, but queued GPU work may until `exec_row_freed`. Keeps `owner` and `is_uav`, so GPU
    /// writes in flight still mark the texture dirty.
    Releasing {
        owner: TexId,
        is_uav: bool,
        own: bool,
    },
}

#[derive(Copy, Clone, Debug)]
pub struct RowEntry {
    pub generation: u32,
    pub state: RowState,
    pub created_frame: u64,
    pub last_real_touch_frame: u64,
    pub last_exact_census_seq: u64,
    pub bind_census_seq: u64,
}

impl RowEntry {
    #[inline]
    const fn empty() -> Self {
        RowEntry {
            generation: 0,
            state: RowState::Free,
            created_frame: 0,
            last_real_touch_frame: 0,
            last_exact_census_seq: 0,
            bind_census_seq: 0,
        }
    }
}

pub struct RowTable {
    entries: Vec<RowEntry>, // index 0 is reserved NULL
    intern_map: RowInternMap,
    cursor: usize,
    live_count: u32,
    releasing_count: u32,
    /// Rows with `key.own`, bound or releasing.
    own_count: u32,
    pub(crate) lf_live_count: Arc<AtomicU32>,
    pub(crate) lf_live_gen: Arc<[AtomicU32]>,
    pub(crate) lf_live_uav: Arc<[AtomicU8]>,
    pub(crate) lf_uav_tag: Arc<[AtomicU32]>,
    /// Per row, what a shader store through it can write: `uav_area_pack`; 0: not known.
    pub(crate) lf_uav_area: Arc<[AtomicU64]>,
    /// Counts of completed exact descriptor-heap censuses, the latest frame, and per row when a census saw it and when it
    /// was last really touched. Stale rows are reclaimed by these.
    pub(crate) lf_exact_census_seq: Arc<AtomicU64>,
    pub(crate) lf_current_frame: Arc<AtomicU64>,
    pub(crate) lf_row_census_seq: Arc<[AtomicU64]>,
    pub(crate) lf_row_real_frame: Arc<[AtomicU64]>,
    /// Descriptor-heap censuses running now. `reclaim_stale_view_rows` does nothing while there are any.
    pub(crate) active_desc_censuses: Arc<AtomicU32>,
}

impl RowTable {
    /// The UAV owner tag of row `i` (< LOCKFREE_ROW_CAP) becomes `tag`.
    #[inline]
    fn store_uav_tag(&self, i: usize, tag: u32) {
        let _ = self.lf_uav_tag[i].swap(tag, Ordering::SeqCst);
    }
    pub fn new(capacity: usize) -> Self {
        let cap = capacity.max(2);
        let mut entries = Vec::with_capacity(cap);
        for _ in 0..cap {
            entries.push(RowEntry::empty());
        }
        let lf_live_gen: Arc<[AtomicU32]> = (0..LOCKFREE_ROW_CAP)
            .map(|_| AtomicU32::new(0))
            .collect::<Vec<_>>()
            .into();
        let lf_live_uav: Arc<[AtomicU8]> = (0..LOCKFREE_ROW_CAP)
            .map(|_| AtomicU8::new(0))
            .collect::<Vec<_>>()
            .into();
        let lf_uav_tag: Arc<[AtomicU32]> = (0..LOCKFREE_ROW_CAP)
            .map(|_| AtomicU32::new(0))
            .collect::<Vec<_>>()
            .into();
        let lf_uav_area: Arc<[AtomicU64]> = (0..LOCKFREE_ROW_CAP).map(|_| AtomicU64::new(0)).collect::<Vec<_>>().into();
        let lf_row_census_seq: Arc<[AtomicU64]> = (0..LOCKFREE_ROW_CAP)
            .map(|_| AtomicU64::new(0))
            .collect::<Vec<_>>()
            .into();
        let lf_row_real_frame: Arc<[AtomicU64]> = (0..LOCKFREE_ROW_CAP)
            .map(|_| AtomicU64::new(0))
            .collect::<Vec<_>>()
            .into();
        RowTable {
            entries,
            intern_map: RowInternMap::default(),
            cursor: 1,
            live_count: 0,
            releasing_count: 0,
            own_count: 0,
            lf_live_count: Arc::new(AtomicU32::new(0)),
            lf_live_gen,
            lf_live_uav,
            lf_uav_tag,
            lf_uav_area,
            lf_exact_census_seq: Arc::new(AtomicU64::new(0)),
            lf_current_frame: Arc::new(AtomicU64::new(0)),
            lf_row_census_seq,
            lf_row_real_frame,
            active_desc_censuses: Arc::new(AtomicU32::new(0)),
        }
    }

    pub fn reset(&mut self, new_capacity: usize) {
        let cap = new_capacity.max(2);
        let clear_n = self.entries.len().min(LOCKFREE_ROW_CAP);
        for i in 0..clear_n {
            self.lf_live_gen[i].store(0, Ordering::Release);
            self.lf_live_uav[i].store(0, Ordering::Relaxed);
            self.lf_row_census_seq[i].store(0, Ordering::Relaxed);
            self.lf_row_real_frame[i].store(0, Ordering::Relaxed);
            self.store_uav_tag(i, 0);
        }
        self.lf_exact_census_seq.store(0, Ordering::Release);
        self.lf_current_frame.store(0, Ordering::Release);
        self.lf_live_count.store(0, Ordering::Release);
        self.entries.clear();
        self.entries.resize(cap, RowEntry::empty());
        self.intern_map.clear();
        self.cursor = 1;
        self.live_count = 0;
        self.releasing_count = 0;
        self.own_count = 0;
    }

    #[inline]
    pub fn capacity(&self) -> usize {
        self.entries.len()
    }

    pub fn resize_capacity(&mut self, new_capacity: usize) {
        let cap = new_capacity.max(2);
        if cap > self.entries.len() {
            self.entries.resize(cap, RowEntry::empty());
        } else if cap < self.entries.len() && self.live_count == 0 && self.releasing_count == 0 {
            self.entries.truncate(cap);
            if self.cursor >= cap {
                self.cursor = 1;
            }
        }
    }

    #[inline]
    pub fn live_count(&self) -> u32 {
        self.live_count
    }

    #[inline]
    pub fn releasing_count(&self) -> u32 {
        self.releasing_count
    }

    #[inline]
    pub fn own_count(&self) -> u32 {
        self.own_count
    }

    /// At most an eighth of the table are rows of their own, and the last 64th stays free for shared ones: without a
    /// shared row a view cannot be made at all.
    #[inline]
    pub fn has_room_for_own(&self) -> bool {
        let usable = self.entries.len().saturating_sub(1);
        let used = (self.live_count + self.releasing_count) as usize;
        (self.own_count as usize) < usable.div_ceil(8) && used + usable / 64 < usable
    }

    #[inline]
    pub fn has_free(&self) -> bool {
        let usable = (self.entries.len().saturating_sub(1)) as u32;
        self.live_count + self.releasing_count < usable
    }

    #[inline]
    pub fn get(&self, row: RowId) -> Option<&RowEntry> {
        let i = row.0 as usize;
        if i == 0 || i >= self.entries.len() {
            None
        } else {
            Some(&self.entries[i])
        }
    }

    #[inline]
    pub fn get_mut(&mut self, row: RowId) -> Option<&mut RowEntry> {
        let i = row.0 as usize;
        if i == 0 || i >= self.entries.len() {
            None
        } else {
            Some(&mut self.entries[i])
        }
    }

    #[inline]
    pub fn is_bound_uav(&self, row: RowId) -> bool {
        matches!(
            self.get(row).map(|e| e.state),
            Some(RowState::Bound { is_uav: true, .. })
        )
    }

    #[inline]
    pub fn set_uav_tag_lf(&self, row: RowId, tag: u32) {
        let i = row.0 as usize;
        if i > 0 && i < LOCKFREE_ROW_CAP {
            self.store_uav_tag(i, tag);
        }
    }

    /// Advances the frame that real touches are stamped with.
    #[inline]
    pub fn note_frame(&self, frame: u64) {
        self.lf_current_frame.fetch_max(frame, Ordering::Release);
    }

    /// An exact descriptor-heap census ended at `frame`.
    #[inline]
    pub fn note_exact_census(&mut self, frame: u64) -> u64 {
        self.lf_current_frame.fetch_max(frame, Ordering::Release);
        let next = self.lf_exact_census_seq.load(Ordering::Acquire).saturating_add(1);
        self.lf_exact_census_seq.store(next, Ordering::Release);
        next
    }

    /// The last exact census that saw `row` in a descriptor heap (0 = never).
    #[inline]
    pub fn row_last_exact_census_seq(&self, row: RowId) -> u64 {
        let Some(e) = self.get(row) else {
            return 0;
        };
        let i = row.0 as usize;
        let lf = if i < LOCKFREE_ROW_CAP {
            self.lf_row_census_seq[i].load(Ordering::Acquire)
        } else {
            0
        };
        e.last_exact_census_seq.max(lf)
    }

    /// The census that missed ones are counted from: the later of the last that saw the row and the one current when it
    /// was bound, so a new row must miss enough censuses after its creation.
    #[inline]
    pub fn row_effective_census_seq(&self, row: RowId) -> u64 {
        let Some(e) = self.get(row) else {
            return 0;
        };
        self.row_last_exact_census_seq(row).max(e.bind_census_seq)
    }

    /// Last frame on which `row` was created, bound again, copied or touched outside a census.
    #[inline]
    pub fn row_last_real_touch_frame(&self, row: RowId) -> u64 {
        let Some(e) = self.get(row) else {
            return 0;
        };
        let i = row.0 as usize;
        let lf = if i < LOCKFREE_ROW_CAP {
            self.lf_row_real_frame[i].load(Ordering::Acquire)
        } else {
            0
        };
        e.last_real_touch_frame.max(e.created_frame).max(lf)
    }

    /// Stamps `row` as seen by the census that is running (`exact_census_seq + 1`).
    #[inline]
    pub fn touch_row_census(&self, row: RowId, expected_gen: u32) {
        let i = row.0 as usize;
        if i == 0 || expected_gen == 0 || i >= LOCKFREE_ROW_CAP {
            return;
        }
        if self.lf_live_gen[i].load(Ordering::Acquire) == expected_gen {
            let target_seq = self.lf_exact_census_seq.load(Ordering::Acquire).saturating_add(1);
            self.lf_row_census_seq[i].fetch_max(target_seq, Ordering::Release);
        }
    }

    /// A census begins or ends. SeqCst, so reclamation sees `active_desc_censuses > 0` during the scan, and all
    /// `lf_row_census_seq` stamps written before `desc_census_end`.
    #[inline]
    pub fn desc_census_begin(&self) {
        self.active_desc_censuses.fetch_add(1, Ordering::SeqCst);
    }

    #[inline]
    pub fn desc_census_end(&self) {
        let _ = self
            .active_desc_censuses
            .try_update(Ordering::SeqCst, Ordering::SeqCst, |v| {
                Some(v.saturating_sub(1))
            });
    }

    #[inline]
    pub fn active_desc_censuses(&self) -> u32 {
        self.active_desc_censuses.load(Ordering::SeqCst)
    }

    /// Stamps `row` as really touched at `frame`. Also moves `lf_row_census_seq` up to `lf_exact_census_seq`, so a
    /// descriptor bind or copy protects the row from being counted as missed.
    #[inline]
    pub fn touch_row_real(&self, row: RowId, expected_gen: u32, frame: u64) {
        let i = row.0 as usize;
        if i == 0 || expected_gen == 0 || i >= LOCKFREE_ROW_CAP {
            return;
        }
        if self.lf_live_gen[i].load(Ordering::Acquire) == expected_gen {
            let f = frame.max(self.lf_current_frame.load(Ordering::Acquire));
            self.lf_row_real_frame[i].fetch_max(f, Ordering::Release);
            let cur_census = self.lf_exact_census_seq.load(Ordering::Acquire);
            self.lf_row_census_seq[i].fetch_max(cur_census, Ordering::Release);
        }
    }

    /// Frees a `Releasing` row once exec says that all queued GPU work with `(row, generation)` has ended. Returns its
    /// owner.
    pub fn mark_freed(&mut self, row: RowId, generation: u32) -> Option<TexId> {
        let i = row.0 as usize;
        let e = self.get_mut(row)?;
        if e.generation == generation {
            if let RowState::Releasing { owner, own, .. } = e.state {
                e.state = RowState::Free;
                e.created_frame = 0;
                e.last_real_touch_frame = 0;
                e.last_exact_census_seq = 0;
                e.bind_census_seq = 0;
                self.releasing_count = self.releasing_count.saturating_sub(1);
                self.own_count -= u32::from(own);
                if i < LOCKFREE_ROW_CAP {
                    self.lf_row_census_seq[i].store(0, Ordering::Relaxed);
                    self.lf_row_real_frame[i].store(0, Ordering::Relaxed);
                    self.store_uav_tag(i, 0);
                }
                return Some(owner);
            }
        }
        None
    }

    /// The row of `key`, or a new one with the next generation. Returns `Some((row_id, generation, is_new))`. An existing
    /// row is found even when the table is full.
    pub fn intern_or_alloc(&mut self, key: RowViewKey, uav_tag: u32) -> Option<(RowId, u32, bool)> {
        let cur_frame = self.lf_current_frame.load(Ordering::Acquire);
        let cur_census = self.lf_exact_census_seq.load(Ordering::Acquire);
        if let Some(&row) = self.intern_map.get(&key) {
            let idx = row.0 as usize;
            if let Some(e) = self.get_mut(row) {
                if matches!(e.state, RowState::Bound { tex, .. } if tex == key.tex) {
                    let g = e.generation;
                    e.last_real_touch_frame = e.last_real_touch_frame.max(cur_frame);
                    e.bind_census_seq = e.bind_census_seq.max(cur_census);
                    if idx < LOCKFREE_ROW_CAP {
                        self.lf_row_real_frame[idx].fetch_max(cur_frame, Ordering::Release);
                    }
                    return Some((row, g, false));
                }
            }
        }
        let n = self.entries.len();
        if n <= 1 || !self.has_free() {
            return None;
        }
        for _ in 1..n {
            let idx = self.cursor;
            self.cursor += 1;
            if self.cursor >= n {
                self.cursor = 1;
            }
            if matches!(self.entries[idx].state, RowState::Free) {
                let g = next_nonzero_gen(self.entries[idx].generation);
                let row = RowId(idx as u32);
                self.entries[idx] = RowEntry {
                    generation: g,
                    state: RowState::Bound {
                        tex: key.tex,
                        is_uav: key.is_uav,
                        refs: 1,
                        key,
                    },
                    created_frame: cur_frame,
                    last_real_touch_frame: cur_frame,
                    last_exact_census_seq: 0,
                    bind_census_seq: cur_census,
                };
                self.intern_map.insert(key, row);
                self.live_count += 1;
                self.own_count += u32::from(key.own != 0);
                self.lf_live_count.store(self.live_count, Ordering::Release);
                if idx < LOCKFREE_ROW_CAP {
                    self.lf_row_census_seq[idx].store(0, Ordering::Relaxed);
                    self.lf_row_real_frame[idx].store(cur_frame, Ordering::Relaxed);
                    self.lf_live_uav[idx].store(u8::from(key.is_uav), Ordering::Relaxed);
                    self.lf_uav_area[idx].store(if key.is_uav { uav_area_pack(&key) } else { 0 }, Ordering::Release);
                    self.store_uav_tag(idx, if key.is_uav { uav_tag } else { 0 });
                    self.lf_live_gen[idx].store(g, Ordering::Release);
                }
                return Some((row, g, true));
            }
        }
        None
    }

    /// One more descriptor copy refers to the row.
    pub fn add_ref(&mut self, row: RowId, expected_gen: u32) -> bool {
        let cur_frame = self.lf_current_frame.load(Ordering::Acquire);
        let cur_census = self.lf_exact_census_seq.load(Ordering::Acquire);
        let idx = row.0 as usize;
        let ok = {
            let Some(e) = self.get_mut(row) else {
                return false;
            };
            if e.generation != expected_gen {
                return false;
            }
            if let RowState::Bound { refs, .. } = &mut e.state {
                *refs = refs.saturating_add(1);
                e.last_real_touch_frame = e.last_real_touch_frame.max(cur_frame);
                e.bind_census_seq = e.bind_census_seq.max(cur_census);
                true
            } else {
                false
            }
        };
        if ok && idx < LOCKFREE_ROW_CAP {
            self.lf_row_real_frame[idx].fetch_max(cur_frame, Ordering::Release);
        }
        ok
    }

    /// One less reference. At 0 the row becomes `Releasing` and leaves the content map; returns `Some((tex_id,
    /// generation))`.
    pub fn drop_ref(&mut self, row: RowId, expected_gen: u32) -> Option<(TexId, u32)> {
        let i = row.0 as usize;
        let (owner, g, key_to_remove) = {
            let e = self.get_mut(row)?;
            if e.generation != expected_gen {
                return None;
            }
            let g = e.generation;
            if let RowState::Bound { tex, is_uav, refs, key } = &mut e.state {
                if *refs > 1 {
                    *refs -= 1;
                    return None;
                }
                let owner = *tex;
                let uav = *is_uav;
                let k = *key;
                e.state = RowState::Releasing { owner, is_uav: uav, own: k.own != 0 };
                (owner, g, k)
            } else {
                return None;
            }
        };
        if self.intern_map.get(&key_to_remove) == Some(&row) {
            self.intern_map.remove(&key_to_remove);
        }
        self.live_count = self.live_count.saturating_sub(1);
        self.lf_live_count.store(self.live_count, Ordering::Release);
        self.releasing_count = self.releasing_count.saturating_add(1);
        if i < LOCKFREE_ROW_CAP {
            self.lf_live_gen[i].store(0, Ordering::Release);
            // lf_uav_tag stays until mark_freed, for GPU writes in flight.
        }
        Some((owner, g))
    }

    /// Retires a bound row whatever its count (resource teardown). Returns `Some((tex_id, generation))`.
    pub fn force_retire(&mut self, row: RowId) -> Option<(TexId, u32)> {
        let i = row.0 as usize;
        let (tex, g, key_to_remove) = {
            let e = self.get_mut(row)?;
            let g = e.generation;
            if let RowState::Bound { tex, is_uav, key, .. } = e.state {
                e.state = RowState::Releasing { owner: tex, is_uav, own: key.own != 0 };
                (tex, g, key)
            } else {
                return None;
            }
        };
        if self.intern_map.get(&key_to_remove) == Some(&row) {
            self.intern_map.remove(&key_to_remove);
        }
        self.live_count = self.live_count.saturating_sub(1);
        self.lf_live_count.store(self.live_count, Ordering::Release);
        self.releasing_count = self.releasing_count.saturating_add(1);
        if i < LOCKFREE_ROW_CAP {
            self.lf_live_gen[i].store(0, Ordering::Release);
        }
        Some((tex, g))
    }

    /// Checks that `intern_map` and the `RowState::Bound` entries match one to one.
    pub fn assert_intern_invariants(&self) {
        assert_eq!(
            self.intern_map.len(),
            self.live_count as usize,
            "row intern_map len {} != live_count {}",
            self.intern_map.len(),
            self.live_count
        );
        for (&k, &row) in &self.intern_map {
            let e = self
                .get(row)
                .expect("intern_map references out-of-range row");
            match e.state {
                RowState::Bound { tex, is_uav, key, .. } => {
                    assert_eq!(key, k, "intern_map key mismatch on row {:?}", row);
                    assert_eq!(tex, k.tex, "intern_map tex mismatch on row {:?}", row);
                    assert_eq!(is_uav, k.is_uav, "intern_map is_uav mismatch on row {:?}", row);
                }
                other => panic!("intern_map points to non-bound row {:?}: {:?}", row, other),
            }
        }
        for (i, e) in self.entries.iter().enumerate().skip(1) {
            if let RowState::Bound { key, .. } = e.state {
                assert_eq!(
                    self.intern_map.get(&key),
                    Some(&RowId(i as u32)),
                    "bound row {} missing from intern_map",
                    i
                );
            }
        }
    }

    /// The UAV texture that owns `row`, also while the row is `Releasing`.
    pub fn uav_owner(&self, row: RowId) -> Option<TexId> {
        let e = self.get(row)?;
        match e.state {
            RowState::Bound {
                tex, is_uav: true, ..
            } => Some(tex),
            RowState::Releasing {
                owner,
                is_uav: true,
                ..
            } => Some(owner),
            _ => None,
        }
    }

    pub fn iter_bound(&self) -> impl Iterator<Item = (RowId, u32, TexId, bool)> + '_ {
        self.entries
            .iter()
            .enumerate()
            .skip(1)
            .filter_map(|(i, e)| match e.state {
                RowState::Bound { tex, is_uav, .. } => {
                    Some((RowId(i as u32), e.generation, tex, is_uav))
                }
                _ => None,
            })
    }

    pub fn iter_releasing(&self) -> impl Iterator<Item = (RowId, u32, TexId, bool)> + '_ {
        self.entries
            .iter()
            .enumerate()
            .skip(1)
            .filter_map(|(i, e)| match e.state {
                RowState::Releasing { owner, is_uav, .. } => {
                    Some((RowId(i as u32), e.generation, owner, is_uav))
                }
                _ => None,
            })
    }
}
