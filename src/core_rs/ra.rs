// The single owner of placed surfaces, descriptor rows, target pins and UAV tags. Safe Rust, no callback under a lock.
// Coherence of texture and memory is in `coherence.rs` alone.

use std::collections::{BTreeMap, HashMap};
use std::hash::{BuildHasher, Hasher};

use crate::core::effects::Effect;
use crate::core::ids::{next_nonzero_gen, RowId, TexId};
use crate::core::rows::{RowState, RowTable, RowViewKey};
use crate::core::surface::{PlacedKey, Surface, ViewDesc, MEM_PAGE};

#[derive(Default, Clone)]
struct FastBuildHasher;

struct FastHasher {
    state: u64,
}

impl BuildHasher for FastBuildHasher {
    type Hasher = FastHasher;
    #[inline]
    fn build_hasher(&self) -> Self::Hasher {
        FastHasher { state: 0 }
    }
}

impl Hasher for FastHasher {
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

type FastMap<K, V> = HashMap<K, V, FastBuildHasher>;

#[derive(Debug, PartialEq, Eq)]
pub enum RaError {
    InvalidTexId(TexId),
    InvalidRow(RowId),
    RetiringSurface(TexId),
    RowTableExhausted,
}

#[derive(Debug)]
pub struct ApplyOutput {
    pub tex_id: TexId,
    pub row_id: RowId,
    pub row_gen: u32,
    pub effects: Vec<Effect>,
}

impl ApplyOutput {
    fn empty() -> Self {
        ApplyOutput {
            tex_id: TexId::INVALID,
            row_id: RowId::NULL,
            row_gen: 0,
            effects: Vec::new(),
        }
    }
}

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct RaStats {
    pub live_surfaces: u32,
    pub retiring_surfaces: u32,
    pub placed_entries: u32,
    pub live_rows: u32,
}

/// What `ResourceAuthority::reclaim_stale_view_rows` did.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct StaleRowReclaimStats {
    pub superseded_dropped: u32,
    pub general_dropped: u32,
    pub live_rows_before: u32,
    pub live_rows_after: u32,
}

// Generational slot map (index 0 is invalid).
struct Slot<T> {
    generation: u32,
    value: Option<T>,
}

struct SlotMap<T> {
    slots: Vec<Slot<T>>,
    free: Vec<u32>,
    len: u32,
}

impl<T> SlotMap<T> {
    fn new() -> Self {
        SlotMap {
            slots: vec![Slot {
                generation: 0,
                value: None,
            }],
            free: Vec::new(),
            len: 0,
        }
    }

    fn clear(&mut self) {
        self.slots.truncate(1);
        self.free.clear();
        self.len = 0;
    }

    fn insert_with(&mut self, make: impl FnOnce(u32, u32) -> T) -> (u32, u32) {
        if let Some(idx) = self.free.pop() {
            let s = &mut self.slots[idx as usize];
            s.generation = next_nonzero_gen(s.generation);
            let g = s.generation;
            s.value = Some(make(idx, g));
            self.len += 1;
            (idx, g)
        } else {
            let idx = self.slots.len() as u32;
            let g = 1u32;
            self.slots.push(Slot {
                generation: g,
                value: Some(make(idx, g)),
            });
            self.len += 1;
            (idx, g)
        }
    }

    #[inline]
    fn get(&self, idx: u32, generation: u32) -> Option<&T> {
        let s = self.slots.get(idx as usize)?;
        if s.generation == generation {
            s.value.as_ref()
        } else {
            None
        }
    }

    #[inline]
    fn get_mut(&mut self, idx: u32, generation: u32) -> Option<&mut T> {
        let s = self.slots.get_mut(idx as usize)?;
        if s.generation == generation {
            s.value.as_mut()
        } else {
            None
        }
    }

    fn remove(&mut self, idx: u32, generation: u32) -> Option<T> {
        let s = self.slots.get_mut(idx as usize)?;
        if s.generation == generation {
            let v = s.value.take();
            if v.is_some() {
                self.len -= 1;
                self.free.push(idx);
            }
            v
        } else {
            None
        }
    }

    fn iter(&self) -> impl Iterator<Item = &T> {
        self.slots.iter().skip(1).filter_map(|s| s.value.as_ref())
    }

    #[inline]
    fn slots_len(&self) -> usize {
        self.slots.len()
    }

    #[inline]
    fn slot_at(&self, idx: usize) -> Option<&T> {
        self.slots.get(idx).and_then(|s| s.value.as_ref())
    }
}

pub struct ResourceAuthority {
    surfaces: SlotMap<Surface>,
    placed_map: FastMap<PlacedKey, TexId>,
    placed_by_va: BTreeMap<u64, Vec<PlacedKey>>,
    placed_min_va: u64,
    placed_max_va: u64,
    placed_max_bytes: u64,
    tag_to_surfaces: FastMap<u32, Vec<TexId>>,
    consumer_seq: u64,
    min_active_consumer_seq: u64,
    pub(crate) rows: RowTable,
    /// Completed exact descriptor-heap censuses.
    exact_census_seq: u64,
    /// Highest frame number seen.
    current_frame: u64,
    /// Where pass 1 of `reclaim_stale_view_rows` goes on (surfaces).
    reclaim_surf_cursor: usize,
    /// The last `RowViewKey::own` given out.
    own_seq: u32,
    /// Where `reclaim_own_rows` goes on.
    reclaim_own_cursor: usize,
    /// Where pass 2 of `reclaim_stale_view_rows` goes on (rows).
    reclaim_row_cursor: usize,
}

impl ResourceAuthority {
    pub fn new(view_rows: usize) -> Self {
        ResourceAuthority {
            surfaces: SlotMap::new(),
            placed_map: FastMap::default(),
            placed_by_va: BTreeMap::new(),
            placed_min_va: u64::MAX,
            placed_max_va: 0,
            placed_max_bytes: 0,
            tag_to_surfaces: FastMap::default(),
            consumer_seq: 0,
            min_active_consumer_seq: 0,
            rows: RowTable::new(view_rows),
            exact_census_seq: 0,
            current_frame: 0,
            reclaim_surf_cursor: 1,
            own_seq: 0,
            reclaim_own_cursor: 1,
            reclaim_row_cursor: 1,
        }
    }

    #[inline]
    pub fn set_consumer_watermarks(&mut self, consumer_seq: u64, min_active_seq: u64) {
        self.consumer_seq = consumer_seq;
        self.min_active_consumer_seq = min_active_seq;
    }

    pub fn set_row_capacity(&mut self, view_rows: usize) {
        self.rows.resize_capacity(view_rows);
    }

    pub fn reset_gfx_domain(&mut self, new_view_rows: usize) {
        self.surfaces.clear();
        self.placed_map.clear();
        self.placed_by_va.clear();
        self.placed_min_va = u64::MAX;
        self.placed_max_va = 0;
        self.placed_max_bytes = 0;
        self.tag_to_surfaces.clear();
        self.consumer_seq = 0;
        self.min_active_consumer_seq = 0;
        self.rows.reset(new_view_rows);
        self.exact_census_seq = 0;
        self.current_frame = 0;
        self.reclaim_surf_cursor = 1;
        self.reclaim_row_cursor = 1;
    }

    #[inline]
    fn placed_index_insert(&mut self, key: PlacedKey, tid: TexId, span_bytes: u64) {
        let was_present = self.placed_map.insert(key, tid).is_some();
        if !was_present {
            self.placed_by_va.entry(key.va).or_default().push(key);
        }
        let s_bytes = span_bytes.max(MEM_PAGE);
        let s_end = key.va.saturating_add(s_bytes);
        if key.va < self.placed_min_va {
            self.placed_min_va = key.va;
        }
        if s_end > self.placed_max_va {
            self.placed_max_va = s_end;
        }
        if s_bytes > self.placed_max_bytes {
            self.placed_max_bytes = s_bytes;
        }
    }

    #[inline]
    fn placed_index_remove(&mut self, key: &PlacedKey) -> Option<TexId> {
        let old = self.placed_map.remove(key)?;
        if let Some(v) = self.placed_by_va.get_mut(&key.va) {
            if let Some(pos) = v.iter().position(|k| k == key) {
                v.swap_remove(pos);
            }
            if v.is_empty() {
                self.placed_by_va.remove(&key.va);
            }
        }
        if self.placed_map.is_empty() {
            self.placed_min_va = u64::MAX;
            self.placed_max_va = 0;
            self.placed_max_bytes = 0;
        }
        Some(old)
    }

    #[inline]
    pub fn surface(&self, id: TexId) -> Option<&Surface> {
        self.surfaces.get(id.index(), id.generation())
    }

    /// Number of completed exact descriptor-heap censuses.
    #[inline]
    pub fn exact_census_seq(&self) -> u64 {
        self.exact_census_seq
    }

    /// Latest frame number.
    #[inline]
    pub fn current_frame(&self) -> u64 {
        self.current_frame
    }

    /// An exact descriptor-heap census ended at `frame`.
    pub fn note_exact_census(&mut self, frame: u64) -> u64 {
        self.current_frame = self.current_frame.max(frame);
        self.exact_census_seq = self.rows.note_exact_census(self.current_frame);
        self.exact_census_seq
    }

    /// Counts running censuses; nothing is reclaimed while there are any.
    #[inline]
    pub fn desc_census_begin(&self) {
        self.rows.desc_census_begin();
    }

    #[inline]
    pub fn desc_census_end(&self) {
        self.rows.desc_census_end();
    }

    #[inline]
    pub fn active_desc_censuses(&self) -> u32 {
        self.rows.active_desc_censuses()
    }

    /// Stamps `row` as seen by the running census.
    #[inline]
    pub fn touch_row_census(&self, row: RowId, expected_gen: u32) {
        self.rows.touch_row_census(row, expected_gen);
    }

    /// Stamps `row` as really touched at `frame`.
    #[inline]
    pub fn touch_row_real(&self, row: RowId, expected_gen: u32, frame: u64) {
        self.rows.touch_row_real(row, expected_gen, frame);
    }

    /// Drops SRV rows that no descriptor names, with `Effect::ClearRow` for release in GPU order. Resources and textures stay.
    ///
    /// Never dropped: UAV rows, rows with several references, releasing rows, rows of released surfaces, rows seen in recent
    /// exact censuses or touched lately. Without `min_missed_exact_censuses` exact censuses (at least 1) nothing is dropped.
    ///
    /// Pass 1: rows of a surface that has another row seen by the latest exact census.
    /// Pass 2, only with `allow_general`: rows that missed at least max(min_missed_exact_censuses, 6) censuses and
    /// max(min_stale_frames, 180) frames, or the caller's own limits when the table is full; oldest touch first.
    /// Both passes look at part of the table per call and go on there the next time.
    pub fn reclaim_stale_view_rows(
        &mut self,
        now_frame: u64,
        min_stale_frames: u64,
        min_missed_exact_censuses: u64,
        max_drop: usize,
        allow_general: bool,
    ) -> (ApplyOutput, StaleRowReclaimStats) {
        let live_before = self.rows.live_count();
        let mut out = ApplyOutput::empty();
        // A running census may be about to find the row, so reclamation from `imageDescWords` waits for its end.
        if self.rows.active_desc_censuses() > 0 {
            return (
                out,
                StaleRowReclaimStats {
                    superseded_dropped: 0,
                    general_dropped: 0,
                    live_rows_before: live_before,
                    live_rows_after: live_before,
                },
            );
        }
        let eff_frame = now_frame.max(self.current_frame);
        self.current_frame = eff_frame;
        self.rows.note_frame(eff_frame);

        let cur_census = self.exact_census_seq;
        let p1_min_missed = min_missed_exact_censuses.max(1);
        if max_drop == 0 || cur_census == 0 || cur_census < p1_min_missed {
            return (
                out,
                StaleRowReclaimStats {
                    superseded_dropped: 0,
                    general_dropped: 0,
                    live_rows_before: live_before,
                    live_rows_after: live_before,
                },
            );
        }

        // Pass 1: rows superseded by a sibling that is in use.
        let mut p1_cands: Vec<(RowId, u32)> = Vec::new();
        let slots_len = self.surfaces.slots_len();
        if slots_len > 1 {
            let n_slots = slots_len - 1;
            let mut cursor = self.reclaim_surf_cursor;
            if cursor == 0 || cursor >= slots_len {
                cursor = 1;
            }
            for _ in 0..n_slots {
                let idx = cursor;
                cursor += 1;
                if cursor >= slots_len {
                    cursor = 1;
                }
                let Some(s) = self.surfaces.slot_at(idx) else {
                    continue;
                };
                if s.released || s.rows.is_empty() {
                    continue;
                }
                let has_live_census_sibling = s.rows.iter().any(|&r2| {
                    matches!(self.rows.get(r2).map(|e| e.state), Some(RowState::Bound { .. }))
                        && self.rows.row_last_exact_census_seq(r2) == cur_census
                });
                for &r in &s.rows {
                    let Some(e) = self.rows.get(r) else {
                        continue;
                    };
                    let RowState::Bound {
                        is_uav: false,
                        refs: 1,
                        key,
                        ..
                    } = e.state
                    else {
                        continue;
                    };
                    // A slot's own row is of no use once no slot names it: nothing finds it again.
                    if !has_live_census_sibling && key.own == 0 {
                        continue;
                    }
                    let eff_census = self.rows.row_effective_census_seq(r);
                    if cur_census.saturating_sub(eff_census) < p1_min_missed {
                        continue;
                    }
                    let real_frame = self.rows.row_last_real_touch_frame(r);
                    if eff_frame.saturating_sub(real_frame) < min_stale_frames {
                        continue;
                    }
                    p1_cands.push((r, e.generation));
                    if p1_cands.len() >= max_drop {
                        break;
                    }
                }
                if p1_cands.len() >= max_drop {
                    break;
                }
            }
            self.reclaim_surf_cursor = cursor;
        }

        let mut superseded_dropped = 0u32;
        for (row, row_gen) in p1_cands {
            // Census and touches run on other threads without this lock: check again right before the drop.
            if self.rows.active_desc_censuses() > 0 {
                break;
            }
            let eff_census = self.rows.row_effective_census_seq(row);
            if cur_census.saturating_sub(eff_census) < p1_min_missed {
                continue;
            }
            let real_frame = self.rows.row_last_real_touch_frame(row);
            if eff_frame.saturating_sub(real_frame) < min_stale_frames {
                continue;
            }
            let drop_out = self.drop_row(row, row_gen);
            if !drop_out.effects.is_empty() {
                out.effects.extend(drop_out.effects);
                superseded_dropped += 1;
            }
        }

        // Pass 2: rows nobody uses, on any surface.
        let mut general_dropped = 0u32;
        let remaining = max_drop.saturating_sub(superseded_dropped as usize);
        if allow_general && remaining > 0 {
            let emergency = !self.rows.has_free();
            let p2_min_missed = if emergency {
                min_missed_exact_censuses.max(1)
            } else {
                min_missed_exact_censuses.max(6)
            };
            let p2_min_stale = if emergency {
                min_stale_frames
            } else {
                min_stale_frames.max(180)
            };
            let n = self.rows.capacity();
            if cur_census >= p2_min_missed && n > 1 {
                let usable = n - 1;
                let scan_budget = if emergency {
                    usable
                } else {
                    usable.min(65_536)
                };
                let pool_cap = if emergency {
                    remaining
                } else {
                    remaining.saturating_mul(2)
                };
                let mut cursor = self.reclaim_row_cursor;
                if cursor == 0 || cursor >= n {
                    cursor = 1;
                }
                let mut p2_cands: Vec<(u64, RowId, u32)> = Vec::new();
                for _ in 0..scan_budget {
                    let idx = cursor;
                    cursor += 1;
                    if cursor >= n {
                        cursor = 1;
                    }
                    let row = RowId(idx as u32);
                    let Some(e) = self.rows.get(row) else {
                        continue;
                    };
                    let RowState::Bound {
                        tex,
                        is_uav: false,
                        refs: 1,
                        ..
                    } = e.state
                    else {
                        continue;
                    };
                    let Some(s) = self.surface(tex) else {
                        continue;
                    };
                    if s.released {
                        continue;
                    }
                    let eff_census = self.rows.row_effective_census_seq(row);
                    if cur_census.saturating_sub(eff_census) < p2_min_missed {
                        continue;
                    }
                    let real_frame = self.rows.row_last_real_touch_frame(row);
                    if eff_frame.saturating_sub(real_frame) < p2_min_stale {
                        continue;
                    }
                    p2_cands.push((real_frame, row, e.generation));
                    if p2_cands.len() >= pool_cap {
                        break;
                    }
                }
                self.reclaim_row_cursor = cursor;
                if p2_cands.len() > remaining {
                    p2_cands.select_nth_unstable_by_key(remaining, |c| c.0);
                    p2_cands.truncate(remaining);
                }
                p2_cands.sort_unstable_by_key(|c| (c.0, c.1.0));
                for (_, row, row_gen) in p2_cands {
                    // Census and touches run on other threads without this lock: check again right before the drop.
                    if self.rows.active_desc_censuses() > 0 {
                        break;
                    }
                    let eff_census = self.rows.row_effective_census_seq(row);
                    if cur_census.saturating_sub(eff_census) < p2_min_missed {
                        continue;
                    }
                    let real_frame = self.rows.row_last_real_touch_frame(row);
                    if eff_frame.saturating_sub(real_frame) < p2_min_stale {
                        continue;
                    }
                    let drop_out = self.drop_row(row, row_gen);
                    if !drop_out.effects.is_empty() {
                        out.effects.extend(drop_out.effects);
                        general_dropped += 1;
                    }
                }
            }
        }

        let live_after = self.rows.live_count();
        (
            out,
            StaleRowReclaimStats {
                superseded_dropped,
                general_dropped,
                live_rows_before: live_before,
                live_rows_after: live_after,
            },
        )
    }

    /// Drops slots' own rows (`RowViewKey::own`) that no descriptor names: `min_missed` exact censuses and `min_stale_frames` have
    /// passed since one did. Nothing finds such a row again. Part of the table per call, from where the last call stopped.
    pub fn reclaim_own_rows(&mut self, now_frame: u64, min_stale_frames: u64, min_missed: u64, max_drop: usize) -> (ApplyOutput, u32) {
        let mut out = ApplyOutput::empty();
        let mut dropped = 0u32;
        let min_missed = min_missed.max(1);
        let now = now_frame.max(self.current_frame);
        self.current_frame = now;
        self.rows.note_frame(now);
        let census = self.exact_census_seq;
        let n = self.rows.capacity();
        if self.rows.active_desc_censuses() > 0 || census < min_missed || self.rows.own_count() == 0 || n < 2 {
            return (out, 0);
        }
        for _ in 0..(n - 1).min(65_536) {
            if dropped as usize >= max_drop || self.rows.active_desc_censuses() > 0 {
                break;
            }
            if self.reclaim_own_cursor == 0 || self.reclaim_own_cursor >= n {
                self.reclaim_own_cursor = 1;
            }
            let row = RowId(self.reclaim_own_cursor as u32);
            self.reclaim_own_cursor += 1;
            let Some(e) = self.rows.get(row) else { continue };
            let RowState::Bound { is_uav: false, refs: 1, key, .. } = e.state else { continue };
            if key.own == 0
                || census.saturating_sub(self.rows.row_effective_census_seq(row)) < min_missed
                || now.saturating_sub(self.rows.row_last_real_touch_frame(row)) < min_stale_frames
            {
                continue;
            }
            let row_gen = e.generation;
            let drop_out = self.drop_row(row, row_gen);
            if !drop_out.effects.is_empty() {
                out.effects.extend(drop_out.effects);
                dropped += 1;
            }
        }
        (out, dropped)
    }

    #[inline]
    pub fn row_is_live(&self, row: RowId, expected_gen: u32) -> Option<bool> {
        let e = self.rows.get(row)?;
        if e.generation != expected_gen {
            return None;
        }
        match e.state {
            RowState::Bound { is_uav, .. } => Some(is_uav),
            _ => None,
        }
    }

    #[inline]
    pub fn uav_owner_tag(&self, row: RowId) -> u32 {
        self.rows
            .uav_owner(row)
            .and_then(|tid| self.surface(tid))
            .map(|s| s.user_tag)
            .unwrap_or(0)
    }

    /// Whether a surface tagged with one of `tex_ids` has live rows, releasing rows or RTV/DSV pins.
    pub fn has_live_rows_pins_or_releasing_for_tags(&self, tex_ids: &[u32]) -> bool {
        for &tag in tex_ids {
            if let Some(list) = self.tag_to_surfaces.get(&tag) {
                for &tid in list {
                    if let Some(s) = self.surface(tid) {
                        if !s.rows.is_empty() || s.releasing_rows != 0 || s.target_pins != 0 {
                            return true;
                        }
                    }
                }
            }
        }
        false
    }

    /// Whether a surface tagged with one of `tex_ids` has live or releasing rows. `target_pins` don't count: resource,
    /// handle and view survive dematerialization, and every RTV, DSV, clear and copy path makes the texture again
    /// (`texture_mat`).
    pub fn has_live_rows_or_releasing_for_tags(&self, tex_ids: &[u32]) -> bool {
        for &tag in tex_ids {
            if let Some(list) = self.tag_to_surfaces.get(&tag) {
                for &tid in list {
                    if let Some(s) = self.surface(tid) {
                        if !s.rows.is_empty() || s.releasing_rows != 0 {
                            return true;
                        }
                    }
                }
            }
        }
        false
    }

    /// Whether a surface tagged with one of `tex_ids` has a live UAV row or a releasing row. Live SRV rows and
    /// `target_pins` are allowed: `patch_view_rows` repoints rows in GPU order.
    pub fn has_live_uav_or_releasing_for_tags(&self, tex_ids: &[u32]) -> bool {
        for &tag in tex_ids {
            if let Some(list) = self.tag_to_surfaces.get(&tag) {
                for &tid in list {
                    if let Some(s) = self.surface(tid) {
                        if s.releasing_rows != 0 {
                            return true;
                        }
                        for &row in &s.rows {
                            if self.rows.is_bound_uav(row) {
                                return true;
                            }
                        }
                    }
                }
            }
        }
        false
    }

    /// Whether `tex_ids` have surfaces and none of them has live rows, releasing rows or RTV/DSV pins. Such a texture
    /// need not be made again when its pages are remapped. False without surfaces.
    pub fn is_tracked_rowless_for_tags(&self, tex_ids: &[u32]) -> bool {
        let mut saw_surface = false;
        for &tag in tex_ids {
            if let Some(list) = self.tag_to_surfaces.get(&tag) {
                for &tid in list {
                    if let Some(s) = self.surface(tid) {
                        saw_surface = true;
                        if !s.rows.is_empty() || s.releasing_rows != 0 || s.target_pins != 0 {
                            return false;
                        }
                    }
                }
            }
        }
        saw_surface
    }

    /// Whether a surface tagged with one of `tex_ids` has an RTV/DSV pin or a releasing row. For writable textures
    /// without a mapped page, whose live rows can be repointed on the GPU.
    pub fn has_pins_or_releasing_for_tags(&self, tex_ids: &[u32]) -> bool {
        for &tag in tex_ids {
            if let Some(list) = self.tag_to_surfaces.get(&tag) {
                for &tid in list {
                    if let Some(s) = self.surface(tid) {
                        if s.target_pins != 0 || s.releasing_rows != 0 {
                            return true;
                        }
                    }
                }
            }
        }
        false
    }

    pub fn create_texture(
        &mut self,
        key: PlacedKey,
        bytes: u64,
        writable: bool,
    ) -> ApplyOutput {
        let (idx, g) = self.surfaces.insert_with(|idx, g| Surface {
            id: TexId::new(idx, g),
            key,
            placed_key: None,
            bytes,
            writable,
            is_placed: false,
            released: false,
            rows: Vec::new(),
            releasing_rows: 0,
            target_pins: 0,
            retire_after_consumer_seq: None,
            user_tag: 0,
            user_ptr: 0,
            placed_pins: 0,
            placed_evicted: false,
        });
        let tid = TexId::new(idx, g);
        let mut out = ApplyOutput::empty();
        out.tex_id = tid;
        out
    }

    pub fn set_user_data(&mut self, id: TexId, user_tag: u32, user_ptr: u64) -> Result<(), RaError> {
        let (old_tag, bound_rows) = {
            let s = self
                .surfaces
                .get_mut(id.index(), id.generation())
                .ok_or(RaError::InvalidTexId(id))?;
            let prev = s.user_tag;
            s.user_tag = user_tag;
            if user_ptr != 0 {
                s.user_ptr = user_ptr;
            }
            (prev, if prev != user_tag { s.rows.clone() } else { Vec::new() })
        };
        if old_tag != user_tag {
            if old_tag != 0 {
                if let Some(v) = self.tag_to_surfaces.get_mut(&old_tag) {
                    v.retain(|&x| x != id);
                    if v.is_empty() {
                        self.tag_to_surfaces.remove(&old_tag);
                    }
                }
            }
            if user_tag != 0 {
                self.tag_to_surfaces.entry(user_tag).or_default().push(id);
            }
            for row in bound_rows {
                if self.rows.uav_owner(row) == Some(id) {
                    self.rows.set_uav_tag_lf(row, user_tag);
                }
            }
        }
        Ok(())
    }

    pub fn bind_view_row(
        &mut self,
        tex_id: TexId,
        view_desc: ViewDesc,
        is_uav: bool,
        word1: u32,
        word3: u32,
    ) -> Result<ApplyOutput, RaError> {
        let uav_tag = {
            let s = self
                .surfaces
                .get(tex_id.index(), tex_id.generation())
                .ok_or(RaError::InvalidTexId(tex_id))?;
            if s.released {
                return Err(RaError::RetiringSurface(tex_id));
            }
            s.user_tag
        };
        let key = RowViewKey {
            tex: tex_id,
            format: view_desc.format,
            view_type: view_desc.view_type,
            base_level: view_desc.base_level,
            levels: view_desc.levels,
            base_slice: view_desc.base_slice,
            slices: view_desc.slices,
            is_stencil: view_desc.is_stencil,
            is_uav,
            word1,
            word3,
            own: 0,
        };
        self.bind_key(key, uav_tag)
    }

    /// A second row of the view that `row` shows, always new (`own`), or the view's shared row, bound again if it is gone.
    /// Only for rows that are not written.
    pub fn sibling_row(&mut self, row: RowId, expected_gen: u32, own: bool) -> Result<ApplyOutput, RaError> {
        let mut key = match self.rows.get(row) {
            Some(e) if e.generation == expected_gen => match e.state {
                RowState::Bound { is_uav: false, key, .. } => key,
                _ => return Err(RaError::InvalidRow(row)),
            },
            _ => return Err(RaError::InvalidRow(row)),
        };
        let s = self
            .surfaces
            .get(key.tex.index(), key.tex.generation())
            .ok_or(RaError::InvalidTexId(key.tex))?;
        if s.released {
            return Err(RaError::RetiringSurface(key.tex));
        }
        key.own = 0;
        if own {
            if !self.rows.has_room_for_own() {
                return Err(RaError::RowTableExhausted);
            }
            self.own_seq = self.own_seq.checked_add(1).ok_or(RaError::RowTableExhausted)?;
            key.own = self.own_seq;
        }
        self.bind_key(key, 0)
    }

    pub fn own_row_count(&self) -> u32 {
        self.rows.own_count()
    }

    fn bind_key(&mut self, key: RowViewKey, uav_tag: u32) -> Result<ApplyOutput, RaError> {
        let tex_id = key.tex;
        let (row, row_gen, is_new) = self
            .rows
            .intern_or_alloc(key, uav_tag)
            .ok_or(RaError::RowTableExhausted)?;
        let s = self
            .surfaces
            .get_mut(tex_id.index(), tex_id.generation())
            .unwrap();
        if is_new {
            s.rows.push(row);
        }
        s.retire_after_consumer_seq = None;
        let mut out = ApplyOutput::empty();
        out.tex_id = tex_id;
        out.row_id = row;
        out.row_gen = row_gen;
        if is_new {
            out.effects.push(Effect::PublishRow {
                row,
                generation: row_gen,
            });
        }
        Ok(out)
    }

    pub fn pin_target(&mut self, tex_id: TexId) -> Result<(), RaError> {
        let s = self
            .surfaces
            .get_mut(tex_id.index(), tex_id.generation())
            .ok_or(RaError::InvalidTexId(tex_id))?;
        if s.released {
            return Err(RaError::RetiringSurface(tex_id));
        }
        s.target_pins = s.target_pins.saturating_add(1);
        s.retire_after_consumer_seq = None;
        Ok(())
    }

    pub fn unpin_target(&mut self, tex_id: TexId) -> Result<(), RaError> {
        let Some(s) = self.surfaces.get_mut(tex_id.index(), tex_id.generation()) else {
            return Ok(());
        };
        s.target_pins = s.target_pins.saturating_sub(1);
        Ok(())
    }

    pub fn copy_row(&mut self, row: RowId, expected_gen: u32) -> Result<(), RaError> {
        if self.rows.add_ref(row, expected_gen) {
            Ok(())
        } else {
            Err(RaError::InvalidRow(row))
        }
    }

    pub fn drop_row(&mut self, row: RowId, expected_gen: u32) -> ApplyOutput {
        let mut out = ApplyOutput::empty();
        if let Some((owner, generation)) = self.rows.drop_ref(row, expected_gen) {
            if let Some(s) = self.surfaces.get_mut(owner.index(), owner.generation()) {
                if let Some(pos) = s.rows.iter().position(|&r| r == row) {
                    s.rows.swap_remove(pos);
                }
                s.releasing_rows = s.releasing_rows.saturating_add(1);
            }
            out.effects.push(Effect::ClearRow { row, generation });
        }
        out
    }

    pub fn exec_row_freed(&mut self, row: RowId, generation: u32) {
        if let Some(owner) = self.rows.mark_freed(row, generation) {
            let reclaim = if let Some(s) = self.surfaces.get_mut(owner.index(), owner.generation()) {
                s.releasing_rows = s.releasing_rows.saturating_sub(1);
                s.can_reclaim()
            } else {
                false
            };
            if reclaim {
                self.reclaim_surface(owner);
            }
        }
    }

    pub fn release_texture(&mut self, tex_id: TexId) -> Result<ApplyOutput, RaError> {
        let (rows_to_retire, pkey_opt, key_fallback) = {
            let s = self
                .surfaces
                .get_mut(tex_id.index(), tex_id.generation())
                .ok_or(RaError::InvalidTexId(tex_id))?;
            if s.released {
                return Ok(ApplyOutput::empty());
            }
            s.released = true;
            s.is_placed = false;
            let pk = s.placed_key.take();
            let rows = std::mem::take(&mut s.rows);
            (rows, pk, s.key)
        };
        if let Some(pk) = pkey_opt {
            if self.placed_map.get(&pk) == Some(&tex_id) {
                self.placed_index_remove(&pk);
            }
        } else if self.placed_map.get(&key_fallback) == Some(&tex_id) {
            self.placed_index_remove(&key_fallback);
        }
        let mut out = ApplyOutput::empty();
        out.tex_id = tex_id;
        let mut retired = 0u32;
        for row in rows_to_retire {
            if let Some((_, generation)) = self.rows.force_retire(row) {
                retired += 1;
                out.effects.push(Effect::ClearRow { row, generation });
            }
        }
        let reclaim = if let Some(s) = self.surfaces.get_mut(tex_id.index(), tex_id.generation()) {
            s.releasing_rows = s.releasing_rows.saturating_add(retired);
            s.can_reclaim()
        } else {
            false
        };
        if reclaim {
            self.reclaim_surface(tex_id);
        }
        Ok(out)
    }

    fn reclaim_surface(&mut self, tex_id: TexId) {
        if let Some(s) = self.surfaces.remove(tex_id.index(), tex_id.generation()) {
            if s.user_tag != 0 {
                if let Some(v) = self.tag_to_surfaces.get_mut(&s.user_tag) {
                    v.retain(|&x| x != tex_id);
                    if v.is_empty() {
                        self.tag_to_surfaces.remove(&s.user_tag);
                    }
                }
            }
        }
    }

    pub fn placed_lookup_pin(&mut self, key: PlacedKey) -> Option<(TexId, u64)> {
        let &tid = self.placed_map.get(&key)?;
        let ptr = {
            let s = self.surfaces.get_mut(tid.index(), tid.generation())?;
            if s.released || s.user_ptr == 0 {
                return None;
            }
            s.placed_pins = s.placed_pins.saturating_add(1);
            s.retire_after_consumer_seq = None;
            s.user_ptr
        };
        Some((tid, ptr))
    }

    pub fn placed_register(
        &mut self,
        key: PlacedKey,
        tex_id: TexId,
        bytes: u64,
        user_ptr: u64,
    ) -> Result<Option<(TexId, u64)>, RaError> {
        if let Some(&winner) = self.placed_map.get(&key) {
            let win_ptr = if let Some(ws) = self.surfaces.get_mut(winner.index(), winner.generation()) {
                if !ws.released && ws.user_ptr != 0 {
                    ws.placed_pins = ws.placed_pins.saturating_add(1);
                    ws.retire_after_consumer_seq = None;
                    Some(ws.user_ptr)
                } else {
                    None
                }
            } else {
                None
            };
            if let Some(p) = win_ptr {
                return Ok(Some((winner, p)));
            }
            self.placed_index_remove(&key);
        }
        let (old_pk, span_bytes) = {
            let s = self
                .surfaces
                .get_mut(tex_id.index(), tex_id.generation())
                .ok_or(RaError::InvalidTexId(tex_id))?;
            if s.released {
                return Err(RaError::RetiringSurface(tex_id));
            }
            let prev = s.placed_key.replace(key);
            if bytes > 0 {
                s.bytes = bytes;
            }
            s.is_placed = true;
            s.user_ptr = user_ptr;
            s.placed_pins = s.placed_pins.saturating_add(1);
            s.placed_evicted = false;
            s.retire_after_consumer_seq = None;
            (prev, s.bytes)
        };
        if let Some(prev) = old_pk {
            if prev != key && self.placed_map.get(&prev) == Some(&tex_id) {
                self.placed_index_remove(&prev);
            }
        }
        self.placed_index_insert(key, tex_id, span_bytes);
        Ok(None)
    }

    /// The placed surfaces with this tag leave the cache (include/xn_ra.h `xn_ra_placed_end`); returns their pointers.
    /// Empty: there are none, or one is in use, and then nothing has changed. No waiting time: `consumer` only names the
    /// command lists that were open when the caller first asked.
    pub fn placed_end(&mut self, tag: u32, consumer: &mut u64, max: usize) -> Vec<u64> {
        let Some(tids) = self.tag_to_surfaces.get(&tag) else { return Vec::new() };
        let mut ends = Vec::new();
        for &tid in tids {
            let Some(s) = self.surfaces.get(tid.index(), tid.generation()) else { continue };
            if s.placed_pins > 0 || s.target_pins > 0 || s.releasing_rows > 0 || s.writable { return Vec::new(); }
            if s.is_placed && s.user_ptr != 0 { ends.push(tid); }
        }
        if ends.is_empty() || ends.len() > max { return Vec::new(); }
        if self.min_active_consumer_seq != 0 {
            if *consumer == 0 { *consumer = self.consumer_seq; }
            if self.min_active_consumer_seq <= *consumer { return Vec::new(); }
        }
        let mut out = Vec::with_capacity(ends.len());
        for tid in ends {
            let Some(s) = self.surfaces.get_mut(tid.index(), tid.generation()) else { continue };
            s.is_placed = false;
            out.push(std::mem::take(&mut s.user_ptr));
            let (key, reclaim) = (s.placed_key.take(), s.can_reclaim());
            if let Some(k) = key.filter(|k| self.placed_map.get(k) == Some(&tid)) { self.placed_index_remove(&k); }
            if reclaim { self.reclaim_surface(tid); }
        }
        out
    }

    pub fn placed_unpin(&mut self, tex_id: TexId) -> Option<u64> {
        let (ptr_out, reclaim) = {
            let s = self.surfaces.get_mut(tex_id.index(), tex_id.generation())?;
            s.placed_pins = s.placed_pins.saturating_sub(1);
            let mut ptr = 0u64;
            if s.placed_pins == 0 && s.placed_evicted {
                s.placed_evicted = false;
                ptr = s.user_ptr;
                s.user_ptr = 0;
            }
            (if ptr != 0 { Some(ptr) } else { None }, s.can_reclaim())
        };
        if reclaim {
            self.reclaim_surface(tex_id);
        }
        ptr_out
    }

    pub fn placed_evict_range(&mut self, va: u64, bytes: u64) -> Vec<u64> {
        if bytes == 0 || self.placed_map.is_empty() {
            return Vec::new();
        }
        let hi = va.saturating_add(bytes);
        if hi <= self.placed_min_va || va >= self.placed_max_va {
            return Vec::new();
        }
        let lo_va = va.saturating_sub(self.placed_max_bytes);
        let mut to_evict: Vec<(PlacedKey, TexId)> = Vec::new();
        for (_, keys) in self.placed_by_va.range(lo_va..hi) {
            for &k in keys {
                let Some(&tid) = self.placed_map.get(&k) else {
                    continue;
                };
                let Some(s) = self.surfaces.get(tid.index(), tid.generation()) else {
                    to_evict.push((k, tid));
                    continue;
                };
                let s_hi = k.va.saturating_add(s.bytes.max(MEM_PAGE));
                if k.va < hi && va < s_hi {
                    to_evict.push((k, tid));
                }
            }
        }
        if to_evict.is_empty() {
            return Vec::new();
        }
        let mut evicted_ptrs = Vec::with_capacity(to_evict.len());
        for (k, tid) in to_evict {
            self.placed_index_remove(&k);
            let reclaim = {
                let Some(s) = self.surfaces.get_mut(tid.index(), tid.generation()) else {
                    continue;
                };
                s.is_placed = false;
                s.placed_key = None;
                if s.placed_pins > 0 {
                    s.placed_evicted = true;
                } else {
                    let ptr = s.user_ptr;
                    s.user_ptr = 0;
                    if ptr != 0 {
                        evicted_ptrs.push(ptr);
                    }
                }
                s.can_reclaim()
            };
            if reclaim {
                self.reclaim_surface(tid);
            }
        }
        evicted_ptrs
    }

    /// Whether a placed surface overlaps `[va, va + bytes)`. Lets `xn_ra_placed_evict_unmapped_range` skip the `coh`
    /// lock.
    pub fn has_placed_overlap(&self, va: u64, bytes: u64) -> bool {
        if bytes == 0 || self.placed_map.is_empty() {
            return false;
        }
        let hi = va.saturating_add(bytes);
        if hi <= self.placed_min_va || va >= self.placed_max_va {
            return false;
        }
        let lo_va = va.saturating_sub(self.placed_max_bytes.saturating_add(MEM_PAGE));
        for (_, keys) in self.placed_by_va.range(lo_va..hi) {
            for &k in keys {
                let Some(&tid) = self.placed_map.get(&k) else {
                    continue;
                };
                let Some(s) = self.surfaces.get(tid.index(), tid.generation()) else {
                    return true;
                };
                let actual_bytes = if s.bytes > 0 { s.bytes } else { MEM_PAGE };
                let s_lo_pg = k.va & !(MEM_PAGE - 1);
                let s_hi_pg = (k.va.saturating_add(actual_bytes).saturating_sub(1) & !(MEM_PAGE - 1))
                    .saturating_add(MEM_PAGE);
                if s_lo_pg < hi && va < s_hi_pg {
                    return true;
                }
            }
        }
        false
    }

    /// Evicts placed textures after an unmap by `XMemMapPhysicalPages` or `XMemMapPhysicalPagesScatter` (`pages == NULL` or
    /// `pages[i] == MEM_NONE`).
    ///
    /// `can_evict(user_tag, fully_contained)` must confirm that every backing page is unmapped: a sparse BC texture may have
    /// lost mip 0 only. Pinned, retiring and writable surfaces stay.
    /// A surface with live rows waits while a command list that is open or being submitted may still use it: the consumer is
    /// kept in `retire_after_consumer_seq`. Without rows or active consumers it goes at once.
    pub fn placed_evict_unmapped_range<F>(
        &mut self,
        va: u64,
        bytes: u64,
        mut can_evict: F,
    ) -> Vec<u64>
    where
        F: FnMut(u32, bool) -> bool,
    {
        if bytes == 0 || self.placed_map.is_empty() {
            return Vec::new();
        }
        let hi = va.saturating_add(bytes);
        if hi <= self.placed_min_va || va >= self.placed_max_va {
            return Vec::new();
        }
        let cur_cseq = self.consumer_seq;
        let min_active_cseq = self.min_active_consumer_seq;
        let lo_va = va.saturating_sub(self.placed_max_bytes.saturating_add(MEM_PAGE));
        let mut to_evict: Vec<(PlacedKey, Option<TexId>)> = Vec::new();
        let mut to_latch_c1: Vec<TexId> = Vec::new();
        for (_, keys) in self.placed_by_va.range(lo_va..hi) {
            for &k in keys {
                let Some(&tid) = self.placed_map.get(&k) else {
                    continue;
                };
                let Some(s) = self.surfaces.get(tid.index(), tid.generation()) else {
                    to_evict.push((k, None));
                    continue;
                };
                let actual_bytes = if s.bytes > 0 { s.bytes } else { MEM_PAGE };
                let s_lo_pg = k.va & !(MEM_PAGE - 1);
                let s_hi_pg = (k.va.saturating_add(actual_bytes).saturating_sub(1) & !(MEM_PAGE - 1))
                    .saturating_add(MEM_PAGE);
                if !(s_lo_pg < hi && va < s_hi_pg) {
                    continue;
                }
                if s.writable
                    || (s.key.flags & 4u32) != 0
                    || (k.flags & 4u32) != 0
                    || s.target_pins > 0
                    || s.rows.iter().any(|&r| self.rows.is_bound_uav(r))
                {
                    continue;
                }
                if s.placed_pins > 0 || s.releasing_rows > 0 {
                    continue;
                }
                let fully_contained = s_lo_pg >= va && s_hi_pg <= hi;
                if !can_evict(s.user_tag, fully_contained) {
                    continue;
                }
                if !s.rows.is_empty() && min_active_cseq != 0 {
                    let c1_clear = s
                        .retire_after_consumer_seq
                        .is_some_and(|req| req == 0 || min_active_cseq > req);
                    if !c1_clear {
                        if s.retire_after_consumer_seq.is_none() {
                            to_latch_c1.push(tid);
                        }
                        continue;
                    }
                }
                if !s.rows.is_empty() { crate::core::coherence::hunt(crate::core::coherence::HUNT_ROW_LEFT, k.va); }
                to_evict.push((k, Some(tid)));
            }
        }
        for tid in to_latch_c1 {
            if let Some(s) = self.surfaces.get_mut(tid.index(), tid.generation()) {
                if s.retire_after_consumer_seq.is_none() {
                    s.retire_after_consumer_seq = Some(cur_cseq);
                }
            }
        }
        if to_evict.is_empty() {
            return Vec::new();
        }
        let mut evicted_ptrs = Vec::with_capacity(to_evict.len());
        for (k, tid_opt) in to_evict {
            self.placed_index_remove(&k);
            let Some(tid) = tid_opt else {
                continue;
            };
            let reclaim = {
                let Some(s) = self.surfaces.get_mut(tid.index(), tid.generation()) else {
                    continue;
                };
                s.is_placed = false;
                s.placed_key = None;
                s.retire_after_consumer_seq = None;
                let ptr = s.user_ptr;
                s.user_ptr = 0;
                if ptr != 0 {
                    evicted_ptrs.push(ptr);
                }
                s.can_reclaim()
            };
            if reclaim {
                self.reclaim_surface(tid);
            }
        }
        evicted_ptrs
    }

    pub fn placed_drain_all(&mut self) -> Vec<u64> {
        let keys_and_ids: Vec<(PlacedKey, TexId)> = self.placed_map.drain().collect();
        self.placed_by_va.clear();
        self.placed_min_va = u64::MAX;
        self.placed_max_va = 0;
        self.placed_max_bytes = 0;
        let mut ptrs = Vec::with_capacity(keys_and_ids.len());
        for (_, tid) in keys_and_ids {
            let reclaim = if let Some(s) = self.surfaces.get_mut(tid.index(), tid.generation()) {
                s.is_placed = false;
                s.placed_key = None;
                if s.placed_pins > 0 {
                    s.placed_evicted = true;
                } else {
                    let ptr = s.user_ptr;
                    s.user_ptr = 0;
                    if ptr != 0 {
                        ptrs.push(ptr);
                    }
                }
                s.can_reclaim()
            } else {
                false
            };
            if reclaim {
                self.reclaim_surface(tid);
            }
        }
        ptrs
    }

    pub fn stats(&self) -> RaStats {
        let mut st = RaStats {
            live_surfaces: 0,
            retiring_surfaces: 0,
            placed_entries: self.placed_map.len() as u32,
            live_rows: self.rows.live_count(),
        };
        for s in self.surfaces.iter() {
            if s.released {
                st.retiring_surfaces += 1;
            } else {
                st.live_surfaces += 1;
            }
        }
        st
    }

    pub fn assert_invariants(&self) {
        self.rows.assert_intern_invariants();
        let mut bound_count = 0u32;
        for (row, _, tex_id, _) in self.rows.iter_bound() {
            bound_count += 1;
            let s = self
                .surface(tex_id)
                .expect("bound row points to dead surface");
            assert!(!s.released, "bound row {:?} on released surface {:?}", row, tex_id);
            assert!(s.rows.contains(&row), "surface {:?} missing bound row {:?}", tex_id, row);
        }
        assert_eq!(bound_count, self.rows.live_count());

        let mut rel_count = 0u32;
        for (_, _, owner, _) in self.rows.iter_releasing() {
            rel_count += 1;
            let s = self
                .surface(owner)
                .expect("releasing row points to reclaimed surface");
            assert!(s.releasing_rows > 0);
        }
        assert_eq!(rel_count, self.rows.releasing_count());

        let mut indexed_count = 0usize;
        for (&va, keys) in &self.placed_by_va {
            assert!(!keys.is_empty(), "empty placed_by_va bucket at {:#x}", va);
            for k in keys {
                assert_eq!(k.va, va);
                assert!(self.placed_map.contains_key(k), "placed_by_va stale key");
                indexed_count += 1;
            }
        }
        assert_eq!(indexed_count, self.placed_map.len(), "placed_by_va count mismatch");

        for (&k, &tid) in &self.placed_map {
            let s = self.surface(tid).expect("placed_map points to dead surface");
            assert!(!s.released, "placed_map holds released surface {:?}", tid);
            assert!(s.is_placed, "placed_map surface {:?} missing is_placed", tid);
            assert_eq!(s.placed_key, Some(k));
            assert!(s.bytes.max(MEM_PAGE) <= self.placed_max_bytes);
            assert!(k.va >= self.placed_min_va);
            assert!(k.va.saturating_add(s.bytes.max(MEM_PAGE)) <= self.placed_max_va);
        }

        for s in self.surfaces.iter() {
            assert!(!s.can_reclaim(), "unreclaimed dead surface {:?}", s.id);
        }
    }
}

/// Whether the storage of `user_tag` can go: read-only, unpinned, no GPU data, nothing queued, and every 64 KiB slot
/// either inside the unmapped `[va, hi)` or already unmapped. So a partly unmapped sparse BC texture stays.
pub(crate) fn coh_can_evict_on_unmap(
    coh: &crate::core::coherence::Coherence,
    user_tag: u32,
    va: u64,
    hi: u64,
    fully_contained: bool,
) -> bool {
    if user_tag == 0 {
        return fully_contained;
    }
    let Some(sid) = coh.stor_of_tex(user_tag) else {
        return fully_contained;
    };
    let Some(st) = coh.stor(sid) else {
        return fully_contained;
    };
    if st.removed {
        return fully_contained || st.mapped_slots == 0;
    }
    if st.writable || st.pins != 0 || st.n_gpu != 0 || st.queued != 0 {
        return false;
    }
    if st.slots.is_empty() {
        return fully_contained;
    }
    st.slots
        .iter()
        .all(|sl| (sl.va >= va && sl.va.saturating_add(MEM_PAGE) <= hi) || sl.page.is_none())
}

#[cfg(test)]
mod w13f_tests {
    use super::*;

    fn mk_key(va: u64, fmt: u32) -> PlacedKey {
        PlacedKey {
            va,
            dim: 3,
            samples: 1,
            has_stencil: false,
            width: 256,
            height: 256,
            depth: 1,
            mips: 1,
            format: fmt,
            layout: 0,
            flags: 0,
        }
    }

    #[test]
    fn placed_end_waits_for_users_not_for_time() {
        let mut ra = ResourceAuthority::new(64);
        let place = |ra: &mut ResourceAuthority, n: u64, tag: u32| {
            let k = mk_key(0x40_0000_0000 + n * MEM_PAGE, 98);
            let tid = ra.create_texture(k, MEM_PAGE, false).tex_id;
            ra.set_user_data(tid, tag, 0).unwrap();
            assert_eq!(ra.placed_register(k, tid, MEM_PAGE, 0x1000 + n).unwrap(), None);
            (k, tid)
        };
        const TAG_TEXMEM: u32 = 1 << 31;   // XN_RA_TAG_TEXMEM
        let tag = TAG_TEXMEM | 7;
        let mut seq = 0;
        assert!(ra.placed_end(tag, &mut seq, 4).is_empty(), "no such texture");
        // Two placements of one texture: neither goes while one is pinned.
        let ((ka, a), (kb, b)) = (place(&mut ra, 1, tag), place(&mut ra, 2, tag));
        let (kc, c) = place(&mut ra, 3, TAG_TEXMEM | 8);
        ra.placed_unpin(a);
        assert!(ra.placed_end(tag, &mut seq, 4).is_empty(), "pinned");
        ra.placed_unpin(b);
        ra.placed_unpin(c);
        assert!(ra.placed_end(tag, &mut seq, 1).is_empty(), "no room");
        assert_eq!(ra.placed_lookup_pin(ka), Some((a, 0x1001)), "a refusal changed something");
        ra.placed_unpin(a);
        // A command list open at the first call holds it back; one opened later does not.
        ra.set_consumer_watermarks(5, 5);
        assert!(ra.placed_end(tag, &mut seq, 4).is_empty(), "an open list may use it");
        ra.set_consumer_watermarks(9, 5);
        assert!(ra.placed_end(tag, &mut seq, 4).is_empty());
        ra.set_consumer_watermarks(9, 6);
        let mut got = ra.placed_end(tag, &mut seq, 4);
        got.sort_unstable();
        assert_eq!(got, [0x1001, 0x1002]);
        assert!(ra.placed_end(tag, &mut seq, 4).is_empty(), "twice");
        assert_eq!((ra.placed_lookup_pin(ka), ra.placed_lookup_pin(kb)), (None, None));
        assert_eq!(ra.placed_lookup_pin(kc), Some((c, 0x1003)), "another texture went too");
        ra.placed_unpin(c);
        ra.assert_invariants();
    }

}
