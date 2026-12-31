// Diagnostics of `Coherence`: memory breakdown, queries for the byte check (H), lookups by handle, invariants.

use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};

use super::coh_snap::{FastMap, FastSet};
use super::coherence::{
    Coherence, PartState, Representation, Stor, StorId, COVERED_PAGES, MEM_PAGE, PART_BYTES,
};
use super::ra::ResourceAuthority;
use super::tex_jobs::CohConvertJob;

/// `stor_of_handle` flags (include/tex.h `TEX_HS_*`).
pub const HS_REUSED: u32 = 1;
pub const HS_FREED: u32 = 2;
pub const HS_SCANNED: u32 = 4;
pub const HS_REMOVED: u32 = 8;

/// What matters for readback of one storage (XNATIVE_RB_DIAG); XnCohStorDiag in xn_ra.h.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct StorDiag {
    pub va: u64,
    pub bytes: u64,
    pub write_gen: u64,
    pub rb_epoch: u64,
    pub format: u32,
    pub dim: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub levels: u32,
    pub slices: u32,
    pub mode: u32,
    pub handle: u32,
    pub n_cpu: u32,
    pub n_stale: u32,
    pub n_gpu: u32,
    pub n_both: u32,
    pub mapped_slots: u32,
    pub nslots: u32,
    pub shared_page_slots: u32,
    pub removed: u8,
    pub rb_poison: u8,
    /// `Representation` (0 PrivateTwin, 1 SharedLinear).
    pub rep: u8,
    /// Was SharedLinear once.
    pub sl_was: u8,
    pub _pad: [u8; 4],
}
const _: () = assert!(std::mem::size_of::<StorDiag>() == 104);

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohCounts {
    pub textures: u64,
    pub parts_both: u64,
    pub parts_cpu: u64,
    pub parts_gpu: u64,
    pub store_faults: u64,
    pub load_faults: u64,
    pub jobs_to_twin: u64,
    pub jobs_to_title: u64,
    pub bytes_to_twin: u64,
    pub bytes_to_title: u64,
    pub shared_host_pages: u64,
    pub overlaps_other: u64,
    pub unverified: u64,
}

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohBreakdown {
    pub live_textures: u64,
    pub removed_textures: u64,
    pub writable_textures: u64,
    pub est_gpu_bytes: u64,
    pub removed_gpu_bytes: u64,
    pub ro_bytes: u64,
    pub wr_bytes: u64,
    pub unmapped_slot_bytes: u64,
    pub zero_conv_ro_textures: u64,
    pub zero_conv_ro_bytes: u64,
    pub full_unmap_ro_textures: u64,
    pub full_unmap_ro_bytes: u64,
    pub overlap_va_slot_bytes: u64,
    pub overlap_phys_slot_bytes: u64,
    pub part_unmap_ro_textures: u64,
    pub part_unmap_ro_bytes: u64,
    pub part_unmap_ro_unmap_bytes: u64,
    pub exact_ov_va_ro_bytes: u64,
    pub exact_ov_phys_ro_bytes: u64,
    pub exact_ov_phys_wr_bytes: u64,
    pub same_va_ro_older_bytes: u64,
    pub stale_wr_bytes: u64,
    pub part_stale_wr_bytes: u64,
    pub stale_ro_bytes: u64,
    pub gpu_lost_textures: u64,
    pub gpu_lost_bytes: u64,
}

/// One live storage for the count of physical bytes ([MEM_TWIN_PHYS]); XnCohTwinPhys in xn_ra.h. `layout_bytes` is the
/// guest layout's size, not Metal's: the caller asks exec for that by `handle`.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohTwinPhys {
    pub handle: u32,
    pub stor_id: u32,
    pub layout_bytes: u64,
    /// `TWIN_CLS_*`
    pub cls: u8,
    /// `TWIN_REACH_*`
    pub reach: u8,
    pub _pad: [u8; 6],
}
const _: () = assert!(std::mem::size_of::<CohTwinPhys>() == 24);
const _: () = assert!(std::mem::offset_of!(CohTwinPhys, layout_bytes) == 8);
const _: () = assert!(std::mem::offset_of!(CohTwinPhys, cls) == 16);

/// Most storages one `twin_phys_chunk` call classifies, so that `coh` and `gfx` are not held long.
pub const TWIN_PHYS_CHUNK_MAX: usize = 4096;

// Class, first match wins (xn_ra.h XN_COH_TWIN_CLS_*).
pub const TWIN_CLS_GPU_LOST: u8 = 0;
pub const TWIN_CLS_WR: u8 = 1;
/// Read-only, no slot mapped.
pub const TWIN_CLS_FUNMAP: u8 = 2;
/// Read-only, no Both / Gpu part.
pub const TWIN_CLS_ZCONV: u8 = 3;
/// Read-only, a newer (`announced_seq`) read-only storage with an incompatible layout has the same base VA.
pub const TWIN_CLS_SAMEVA_OLD: u8 = 4;
/// Read-only, shares exact physical bytes with another live storage.
pub const TWIN_CLS_OV_PHYS: u8 = 5;
pub const TWIN_CLS_ACTIVE: u8 = 6;

// Descriptor reach (xn_ra.h XN_COH_TWIN_REACH_*).
/// Live, or not provably dead (untracked, pinned, a releasing row, a row seen in a recent exact census).
pub const TWIN_REACH_LIVE: u8 = 0;
/// Has rows, and each missed at least `TWIN_DEAD_CENSUSES` exact descriptor-heap censuses.
pub const TWIN_REACH_DEAD: u8 = 1;
/// Tracked and rowless (`is_tracked_rowless_for_tags`).
pub const TWIN_REACH_ROWLESS: u8 = 2;
pub const TWIN_DEAD_CENSUSES: u64 = 2;

/// One live storage, for the record of texture places in a capture (`xn_coh_twin_infos`).
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohTwinInfo {
    pub va: u64,
    pub bytes: u64,
    pub plane_at: [u64; 2],
    pub plane_bytes: [u64; 2],
    pub meta_at: [u64; 2],
    pub meta_bytes: [u64; 2],
    pub handle: u32,
    pub stencil: u32,
    pub mode: u32,
    pub dim: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub levels: u32,
    pub slices: u32,
    pub format: u32,
    pub planes: u32,
    pub nmeta: u32,
    pub family: u32,
    pub plane0_e: u32,
    pub plane0_block: u32,
    pub writable: u32,
    pub gpu_lost: u32,
    /// Always `u32::MAX`, "not sparse": the game has no sparse twins, but the capture format has the field.
    pub sparse_first_tail: u32,
    pub ntex: u32,
    pub nslots: u32,
    pub n_cpu: u32,
    pub n_gpu: u32,
    pub n_both: u32,
    pub n_stale: u32,
    pub n_meta: u32,
    pub _pad: u32,
}

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohProbeInfo {
    pub found: bool,
    pub stor_va: u64,
    pub bytes: u64,
    pub handle: u32,
    pub writable: u32,
    pub mode: u32,
    pub width: u32,
    pub height: u32,
    pub format: u32,
    pub nslots: u32,
    pub n_cpu: u32,
    pub n_gpu: u32,
    pub n_both: u32,
    pub n_stale: u32,
}

pub(super) fn h_op_name(code: u8) -> &'static str {
    match code {
        1 => "Add",
        2 => "SyncUp",
        3 => "SyncMerge",
        4 => "SyncOne",
        5 => "EagerWbDone",
        6 => "EndedSync",
        7 => "TouchWrite",
        8 => "TouchRb",
        9 => "TouchEager",
        10 => "CurFin",
        11 => "MapUp",
        12 => "MapCpu",
        13 => "Revive",
        14 => "GpuWrote",
        15 => "Shadow",
        16 => "Demat",
        17 => "Rem",
        18 => "RawGpuW",
        _ => "Other",
    }
}

pub(super) fn h_st_name(s: u8) -> &'static str {
    match s {
        0 => "N",
        1 => "B",
        2 => "C",
        3 => "G",
        4 => "S",
        5 => "M",
        _ => "?",
    }
}

/// Source of all `CohSlot::h_seq` values. It only grows, so a renewed slot never repeats an earlier value.
static H_SEQ: AtomicU64 = AtomicU64::new(1);

#[inline]
pub(super) fn h_next() -> u64 {
    H_SEQ.fetch_add(1, Ordering::Relaxed) + 1
}

/// Sequence and state changes of one slot, for diagnostics; no decision depends on it.
#[derive(Copy, Clone, Debug)]
pub(super) struct SlotHist {
    pub(super) seq: u64,
    pub(super) last_op: [u8; 4],
    pub(super) last_both_op: [u8; 4],
    pub(super) prev_state: [u8; 4],
    pub(super) trans: [u16; 4],
}

impl SlotHist {
    #[inline]
    pub(super) fn new() -> Self {
        Self { seq: h_next(), last_op: [0; 4], last_both_op: [0; 4], prev_state: [0; 4], trans: [0; 4] }
    }
    #[inline]
    pub(super) fn bump(&mut self) { self.seq = h_next(); }
    #[inline]
    pub(super) fn record(&mut self, part: usize, from: PartState, to: PartState, why: u8) {
        self.prev_state[part] = from as u8;
        self.last_op[part] = why;
        if to == PartState::Both { self.last_both_op[part] = why; }
        self.trans[part] = self.trans[part].saturating_add(1);
        self.seq = h_next();
    }
}

/// One part that should equal guest memory (state `Both`, no job, not busy, not being marked). `lo` and `hi` are byte
/// offsets in the storage (`stor_va + lo` is the guest address).
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct HPart {
    pub stor_va: u64,
    pub page: u32,
    pub slot: u32,
    pub part: u8,
    pub fmt: u8,
    pub lo: u64,
    pub hi: u64,
    pub seq: u64,
}

impl Coherence {
    /// What matters for readback of one storage; None for an unknown or freed id.
    pub fn stor_diag(&self, sid: StorId) -> Option<StorDiag> {
        let st = self.stor(sid)?;
        let l = &st.layout;
        Some(StorDiag {
            va: l.va, bytes: l.bytes, write_gen: st.write_gen, rb_epoch: st.rb_epoch,
            format: l.format, dim: l.dim, width: l.width, height: l.height, depth: l.depth, levels: l.levels,
            slices: l.slices, mode: l.mode, handle: st.handle, n_cpu: st.n_cpu, n_stale: st.n_stale, n_gpu: st.n_gpu,
            n_both: st.n_both, mapped_slots: st.mapped_slots, nslots: st.slots.len() as u32,
            shared_page_slots: st.shared_page_slots, removed: u8::from(st.removed), rb_poison: u8::from(st.rb_poison),
            rep: u8::from(st.rep == Representation::SharedLinear), sl_was: u8::from(st.sl_was), _pad: [0; 4],
        })
    }

    #[inline] pub fn counts(&self) -> CohCounts { self.counts }
    #[inline]
    pub fn record_jobs(&mut self, to_title: bool, count: u64, total_bytes: u64) {
        if to_title {
            self.counts.jobs_to_title += count;
            self.counts.bytes_to_title += total_bytes;
        } else {
            self.counts.jobs_to_twin += count;
            self.counts.bytes_to_twin += total_bytes;
        }
    }

    pub(super) fn record_add_slot_overlap_stats(
        &mut self,
        sid: StorId,
        si: usize,
        part: usize,
        pg: Option<u32>,
        stor_va: u64,
        seen_ov: &mut FastSet<StorId>,
    ) {
        let Some(holders) = pg.and_then(|p_no| self.by_page.get(&p_no)).filter(|h| h.len() > 1) else {
            return;
        };
        let (lo, hi) = self.stor(sid).unwrap().slots[si].span_in_page(stor_va, part);
        let (mut has_other, mut has_ov) = (false, false);
        for &(osid, osi) in holders {
            if osid == sid { continue; }
            let Some(ost) = self.stor(osid) else { continue };
            let osl = &ost.slots[osi as usize];
            if osl.holds[part] == PartState::None || (ost.removed && osl.state[part] != PartState::Gpu) {
                continue;
            }
            if !ost.removed { has_other = true; }
            let (l, h) = osl.span_in_page(ost.layout.va, part);
            if l < hi && lo < h {
                has_ov = true;
                if !ost.removed { seen_ov.insert(osid); }
            }
        }
        if has_other && !has_ov { self.counts.shared_host_pages += 1; }
    }

    pub fn tex_at(&self, va: u64) -> u32 {
        let grain = va & !(MEM_PAGE - 1);
        let part = ((va % MEM_PAGE) / PART_BYTES) as usize;
        let mut found = 0u32;
        if let Some(list) = self.by_va.get(&grain) {
            for &(sid, si) in list.iter().rev() {
                let Some(st) = self.stor(sid) else { continue };
                if !st.removed
                    && va >= st.layout.va
                    && va - st.layout.va < st.layout.bytes
                    && (found == 0 || st.slots[si as usize].state[part] != PartState::Stale)
                {
                    found = st.tex_ids.first().copied().unwrap_or(0);
                    if st.slots[si as usize].state[part] != PartState::Stale {
                        break;
                    }
                }
            }
        }
        found
    }

    /// Whether a live read-only storage announced after `st` has the same base address and passes `want`. Age is
    /// `announced_seq`; a `StorId` says nothing about it, because ids are recycled.
    fn has_newer_same_va_ro(&self, st: &Stor, want: impl Fn(&Stor) -> bool) -> bool {
        let first_va = st.layout.va & !(MEM_PAGE - 1);
        self.by_va.get(&first_va).is_some_and(|h| {
            h.iter().any(|&(osid, _)| {
                osid != st.id
                    && self.stor(osid).is_some_and(|o| {
                        o.announced_seq > st.announced_seq
                            && !o.removed
                            && !o.gpu_lost
                            && !o.writable
                            && o.layout.va == st.layout.va
                            && want(o)
                    })
            })
        })
    }

    /// Whether another live storage is among the `holders` of slot `si`'s page or address.
    fn shared_with_live(&self, st: &Stor, si: usize, holders: &[(StorId, u32)]) -> bool {
        holders.iter().any(|&(osid, osi)| {
            !(osid == st.id && osi == si as u32) && self.stor(osid).is_some_and(|o| !o.removed && !o.gpu_lost)
        })
    }

    /// Whether part `p` of slot `si` shares physical bytes with another live storage among `holders`, the page's
    /// `by_page` list. Only the first 64 are checked.
    fn part_has_exact_phys_peer(&self, st: &Stor, si: usize, p: usize, holders: &[(StorId, u32)]) -> bool {
        let sl = &st.slots[si];
        let (lo, hi) = sl.span_in_page(st.layout.va, p);
        holders.iter().take(64).any(|&(osid, osi)| {
            if osid == st.id && osi == si as u32 {
                return false;
            }
            let Some(o) = self.stor(osid) else {
                return false;
            };
            if o.removed || o.gpu_lost {
                return false;
            }
            let osl = &o.slots[osi as usize];
            if osl.holds[p] == PartState::None || osl.span_hi[p] <= osl.span_lo[p] {
                return false;
            }
            let (olo, ohi) = osl.span_in_page(o.layout.va, p);
            olo < hi && lo < ohi
        })
    }

    fn has_exact_phys_overlap(&self, st: &Stor) -> bool {
        st.slots.iter().enumerate().any(|(si, sl)| {
            let Some(h) = sl.page.and_then(|pg| self.by_page.get(&pg)).filter(|h| h.len() > 1) else {
                return false;
            };
            (0..4usize).any(|p| {
                sl.holds[p] != PartState::None
                    && sl.span_hi[p] > sl.span_lo[p]
                    && self.part_has_exact_phys_peer(st, si, p, h)
            })
        })
    }

    /// `TWIN_CLS_*` of a live storage, first match wins.
    pub(super) fn twin_cls(&self, st: &Stor) -> u8 {
        if st.gpu_lost {
            TWIN_CLS_GPU_LOST
        } else if st.writable {
            TWIN_CLS_WR
        } else if st.mapped_slots == 0 {
            TWIN_CLS_FUNMAP
        } else if st.n_both == 0 && st.n_gpu == 0 {
            TWIN_CLS_ZCONV
        } else if self.has_newer_same_va_ro(st, |o| !o.layout.same_reinterpret_layout(&st.layout)) {
            TWIN_CLS_SAMEVA_OLD
        } else if self.has_exact_phys_overlap(st) {
            TWIN_CLS_OV_PHYS
        } else {
            TWIN_CLS_ACTIVE
        }
    }

    /// Classifies the next live storages from `*cursor` (0 = start), at most `min(cap, TWIN_PHYS_CHUNK_MAX)`, and advances
    /// the cursor. Empty: the walk is complete.
    ///
    /// The caller holds `coh` and `gfx` for this call only, so a storage added or recycled between two calls may be missed
    /// or seen again. A chunk with a storage that has rows costs one walk over the bound view rows.
    pub fn twin_phys_chunk(&self, gfx: &ResourceAuthority, cursor: &mut u32, cap: usize) -> Vec<CohTwinPhys> {
        let cap = cap.min(TWIN_PHYS_CHUNK_MAX);
        let mut out: Vec<CohTwinPhys> = Vec::new();
        if cap == 0 {
            return out;
        }
        let census = gfx.exact_census_seq();
        // Tags of the storages that may be dead -> their index in `out`.
        let mut by_tag: FastMap<u32, u32> = FastMap::default();
        let mut i = *cursor as usize;
        while i < self.stors.len() && out.len() < cap {
            let st = self.stors[i].as_ref();
            i += 1;
            let Some(st) = st.filter(|st| !st.removed) else {
                continue;
            };
            let reach = if gfx.is_tracked_rowless_for_tags(&st.tex_ids) {
                TWIN_REACH_ROWLESS
            } else {
                if census >= TWIN_DEAD_CENSUSES && !gfx.has_pins_or_releasing_for_tags(&st.tex_ids) {
                    for &tag in &st.tex_ids {
                        by_tag.insert(tag, out.len() as u32);
                    }
                }
                TWIN_REACH_LIVE
            };
            out.push(CohTwinPhys {
                handle: st.handle,
                stor_id: st.id.0,
                layout_bytes: st.layout.bytes,
                cls: self.twin_cls(st),
                reach,
                _pad: [0; 6],
            });
        }
        *cursor = i as u32;
        if by_tag.is_empty() {
            return out;
        }
        const SEEN_ROW: u8 = 1;
        const LIVE_ROW: u8 = 2;
        let mut rows = vec![0u8; out.len()];
        for (row, _, tex, _) in gfx.rows.iter_bound() {
            let Some(&k) = gfx.surface(tex).and_then(|s| by_tag.get(&s.user_tag)) else {
                continue;
            };
            let missed = gfx.rows.row_effective_census_seq(row).saturating_add(TWIN_DEAD_CENSUSES) <= census;
            rows[k as usize] |= if missed { SEEN_ROW } else { SEEN_ROW | LIVE_ROW };
        }
        for (o, &r) in out.iter_mut().zip(&rows) {
            if r == SEEN_ROW {
                o.reach = TWIN_REACH_DEAD;
            }
        }
        out
    }

    pub fn mem_stats(&self) -> CohBreakdown {
        let mut out = CohBreakdown::default();
        for st in self.stors.iter().flatten() {
            if st.removed {
                continue;
            }
            out.live_textures += 1;
            if st.gpu_lost {
                out.gpu_lost_textures += 1;
                out.gpu_lost_bytes += st.layout.bytes;
                continue;
            }
            out.est_gpu_bytes += st.layout.bytes;
            if st.writable {
                out.writable_textures += 1;
                out.wr_bytes += st.layout.bytes;
                if st.n_stale > 0 && st.n_gpu == 0 && st.mapped_cpu == 0 {
                    if st.n_both == 0 {
                        out.stale_wr_bytes += st.layout.bytes;
                    } else {
                        out.part_stale_wr_bytes += st.layout.bytes;
                    }
                }
            } else {
                out.ro_bytes += st.layout.bytes;
                if st.n_stale > 0 && st.n_gpu == 0 && st.n_both == 0 && st.mapped_cpu == 0 {
                    out.stale_ro_bytes += st.layout.bytes;
                }
                if self.has_newer_same_va_ro(st, |_| true) {
                    out.same_va_ro_older_bytes += st.layout.bytes;
                }
            }
            let mut any_conv = false;
            let mut unmapped = 0u64;
            let mut unmapped_exact_bytes = 0u64;
            let mut dup_va = 0u64;
            let mut dup_phys = 0u64;
            let mut exact_ov_va_bytes = 0u64;
            let mut exact_ov_phys_bytes = 0u64;
            for (si, sl) in st.slots.iter().enumerate() {
                match sl.page {
                    None => {
                        unmapped += 1;
                        for p in 0..4usize {
                            if sl.holds[p] != PartState::None && sl.span_hi[p] > sl.span_lo[p] {
                                unmapped_exact_bytes += sl.span_hi[p] - sl.span_lo[p];
                            }
                        }
                    }
                    Some(pg) => {
                        if let Some(h) = self.by_page.get(&pg) {
                            if self.shared_with_live(st, si, h) {
                                dup_phys += 1;
                                for p in 0..4usize {
                                    if sl.holds[p] == PartState::None || sl.span_hi[p] <= sl.span_lo[p]
                                    {
                                        continue;
                                    }
                                    if self.part_has_exact_phys_peer(st, si, p, h) {
                                        exact_ov_phys_bytes += sl.span_hi[p] - sl.span_lo[p];
                                    }
                                }
                            }
                        }
                    }
                }
                if let Some(h) = self.by_va.get(&sl.va) {
                    if self.shared_with_live(st, si, h) {
                        dup_va += 1;
                        if !st.writable {
                            for p in 0..4usize {
                                if sl.holds[p] == PartState::None || sl.span_hi[p] <= sl.span_lo[p] {
                                    continue;
                                }
                                let s_lo = st.layout.va.saturating_add(sl.span_lo[p]);
                                let s_hi = st.layout.va.saturating_add(sl.span_hi[p]);
                                let has_exact = h.iter().take(64).any(|&(osid, osi)| {
                                    if osid == st.id && osi == si as u32 {
                                        return false;
                                    }
                                    let Some(o) = self.stor(osid) else {
                                        return false;
                                    };
                                    if o.removed || o.gpu_lost {
                                        return false;
                                    }
                                    let osl = &o.slots[osi as usize];
                                    if osl.holds[p] == PartState::None
                                        || osl.span_hi[p] <= osl.span_lo[p]
                                    {
                                        return false;
                                    }
                                    let o_lo = o.layout.va.saturating_add(osl.span_lo[p]);
                                    let o_hi = o.layout.va.saturating_add(osl.span_hi[p]);
                                    o_lo < s_hi && s_lo < o_hi
                                });
                                if has_exact {
                                    exact_ov_va_bytes += sl.span_hi[p] - sl.span_lo[p];
                                }
                            }
                        }
                    }
                }
                if !any_conv
                    && sl
                        .state
                        .iter()
                        .any(|&p| p == PartState::Both || p == PartState::Gpu)
                {
                    any_conv = true;
                }
            }
            out.unmapped_slot_bytes += unmapped * MEM_PAGE;
            out.overlap_va_slot_bytes += dup_va * MEM_PAGE;
            out.overlap_phys_slot_bytes += dup_phys * MEM_PAGE;
            if st.writable {
                out.exact_ov_phys_wr_bytes += exact_ov_phys_bytes;
            } else {
                out.exact_ov_va_ro_bytes += exact_ov_va_bytes;
                out.exact_ov_phys_ro_bytes += exact_ov_phys_bytes;
                if st.mapped_slots > 0 && unmapped > 0 {
                    out.part_unmap_ro_textures += 1;
                    out.part_unmap_ro_bytes += st.layout.bytes;
                    out.part_unmap_ro_unmap_bytes += unmapped_exact_bytes.min(st.layout.bytes);
                }
            }
            if !st.writable && !any_conv {
                out.zero_conv_ro_textures += 1;
                out.zero_conv_ro_bytes += st.layout.bytes;
            }
            if !st.writable && st.mapped_slots == 0 {
                out.full_unmap_ro_textures += 1;
                out.full_unmap_ro_bytes += st.layout.bytes;
            }
        }
        for &sid in &self.dead {
            if let Some(st) = self.stor(sid) {
                out.removed_textures += 1;
                out.removed_gpu_bytes += st.layout.bytes;
            }
        }
        out
    }

    pub fn probe_va(&self, va: u64) -> CohProbeInfo {
        let grain = va & !(MEM_PAGE - 1);
        let mut found: Option<&Stor> = None;
        if let Some(list) = self.by_va.get(&grain) {
            for &(sid, _) in list.iter().rev() {
                if let Some(st) = self.stor(sid) {
                    if !st.removed && st.layout.va == va {
                        found = Some(st);
                        break;
                    }
                }
            }
            if found.is_none() {
                for &(sid, _) in list.iter().rev() {
                    if let Some(st) = self.stor(sid) {
                        if !st.removed
                            && va >= st.layout.va
                            && va < st.layout.va.saturating_add(st.layout.bytes)
                        {
                            found = Some(st);
                            break;
                        }
                    }
                }
            }
        }
        let Some(st) = found else {
            return CohProbeInfo::default();
        };
        let mut info = CohProbeInfo {
            found: true,
            stor_va: st.layout.va,
            bytes: st.layout.bytes,
            handle: st.handle,
            writable: u32::from(st.writable),
            mode: st.layout.mode,
            width: st.layout.width,
            height: st.layout.height,
            format: st.layout.format,
            nslots: st.slots.len() as u32,
            ..CohProbeInfo::default()
        };
        for sl in &st.slots {
            for &p in &sl.state {
                match p {
                    PartState::Cpu => info.n_cpu += 1,
                    PartState::Gpu => info.n_gpu += 1,
                    PartState::Both => info.n_both += 1,
                    PartState::Stale => info.n_stale += 1,
                    _ => {}
                }
            }
        }
        info
    }

    /// All live storages, for the record of texture places in a capture.
    pub fn twin_infos(&self) -> Vec<CohTwinInfo> {
        self.stors.iter().skip(1).flatten().filter(|st| !st.removed).map(Self::stor_info).collect()
    }

    /// The live storage of TexId `tid`. None: no such id, or its storage is gone.
    pub fn twin_info(&self, tid: u32) -> Option<CohTwinInfo> {
        let sid = self.ids.get(tid as usize)?.stor?;
        self.stor(sid).filter(|st| !st.removed).map(Self::stor_info)
    }

    /// The parts of `handle` that should equal guest memory. Read-only.
    pub fn h_parts(&self, handle: u32, out: &mut Vec<HPart>) -> bool {
        let Some(st) = self.h_stor(handle) else { return false };
        let next_handed = self.handed.wrapping_add(1);
        for (si, sl) in st.slots.iter().enumerate() {
            let Some(page) = sl.page else { continue };
            for p in 0..4usize {
                let bit = 1u8 << p;
                if sl.state[p] == PartState::Both && sl.jobs[p] != next_handed && sl.busy & bit == 0 && sl.marking & bit == 0 && sl.span_hi[p] > sl.span_lo[p] {
                    out.push(HPart { stor_va: st.layout.va, page, slot: si as u32, part: p as u8, fmt: st.layout.format as u8, lo: sl.span_lo[p], hi: sl.span_hi[p], seq: sl.h.seq });
                }
            }
        }
        true
    }

    /// Exec handles of live storages with a part in `Both`, ascending, above `after`. Read-only.
    pub fn h_handles(&self, after: u32, cap: usize) -> Vec<u32> {
        let mut v: Vec<u32> = self.stors.iter().flatten().filter(|st| !st.removed && !st.told && st.n_both > 0 && st.handle > after).map(|st| st.handle).collect();
        v.sort_unstable();
        v.dedup();
        v.truncate(cap);
        v
    }

    /// The texture -> guest jobs for guest [lo_va, hi_va) of `handle`. Counts nothing.
    pub fn h_jobs(&self, handle: u32, lo_va: u64, hi_va: u64) -> Option<Vec<CohConvertJob>> {
        let st = self.h_stor(handle)?;
        let all = st.tex_all.as_ref()?;
        let (va, bytes) = (st.layout.va, st.layout.bytes);
        let lo = lo_va.max(va).saturating_sub(va);
        let hi = hi_va.min(va.saturating_add(bytes)).saturating_sub(va);
        let mut out = Vec::new();
        if lo < hi {
            all.emit_jobs(va, st.handle, st.stencil, lo, hi, true, &mut out);
        }
        Some(out)
    }

    /// Storage data, overlaps and history of parts, for the report of a violation. Read-only.
    pub fn h_describe(&self, handle: u32, page: u32) -> String {
        let Some(st) = self.h_stor(handle) else { return String::from("gone") };
        let l = &st.layout;
        let (lo, hi) = (l.va, l.va.saturating_add(l.bytes));
        let (mut va_ov, mut pg_ov, mut pg_both) = (0u32, 0u32, 0u32);
        for o in self.stors.iter().flatten() {
            if o.handle == handle || o.removed || o.told {
                continue;
            }
            if o.layout.va < hi && lo < o.layout.va.saturating_add(o.layout.bytes) {
                va_ov += 1;
            }
            if let Some(sl) = o.slots.iter().find(|sl| sl.page == Some(page)) {
                pg_ov += 1;
                if sl.state.iter().any(|&s| s == PartState::Both) {
                    pg_both += 1;
                }
            }
        }
        let hist = if let Some(sl) = st.slots.iter().find(|sl| sl.page == Some(page)) {
            format!(
                " | hist: p0={}<-{}({}:{}) p1={}<-{}({}:{}) p2={}<-{}({}:{}) p3={}<-{}({}:{}) gpu_lost={}",
                h_op_name(sl.h.last_op[0]), h_st_name(sl.h.prev_state[0]), h_op_name(sl.h.last_both_op[0]), sl.h.trans[0],
                h_op_name(sl.h.last_op[1]), h_st_name(sl.h.prev_state[1]), h_op_name(sl.h.last_both_op[1]), sl.h.trans[1],
                h_op_name(sl.h.last_op[2]), h_st_name(sl.h.prev_state[2]), h_op_name(sl.h.last_both_op[2]), sl.h.trans[2],
                h_op_name(sl.h.last_op[3]), h_st_name(sl.h.prev_state[3]), h_op_name(sl.h.last_both_op[3]), sl.h.trans[3],
                u8::from(st.gpu_lost)
            )
        } else {
            String::new()
        };
        format!(
            "fmt={} {}x{}x{} lv={} sl={} dim={} mode={} planes={} bytes={} wr={} rep={} shared_slots={} | others: va_overlap={} same_page={} (with Both {}){}",
            l.format, l.width, l.height, l.depth, l.levels, l.slices, l.dim, l.mode, l.planes, l.bytes, u8::from(st.writable),
            if st.rep == Representation::SharedLinear { "sl" } else { "pt" }, st.shared_page_slots, va_ov, pg_ov, pg_both, hist
        )
    }

    /// `h_seq` of slot `slot` in the storage with `handle` (0: gone).
    pub fn h_seq(&self, handle: u32, slot: u32) -> u64 {
        self.h_stor(handle).and_then(|st| st.slots.get(slot as usize)).map_or(0, |sl| sl.h.seq)
    }

    /// Gives every slot another `h_seq`, derived from `salt`: no decision may depend on it.
    #[cfg(test)]
    pub(crate) fn h_scramble(&mut self, salt: u64) {
        for (i, st) in self.stors.iter_mut().flatten().enumerate() {
            for (k, sl) in st.slots.iter_mut().enumerate() {
                sl.h.seq = salt.wrapping_mul(0x9e37_79b9_7f4a_7c15) ^ ((i as u64) << 32 | k as u64);
            }
        }
    }

    /// Sets the state and the job stamp of one part.
    #[cfg(test)]
    pub(crate) fn h_set(&mut self, handle: u32, slot: usize, part: usize, to: PartState, job: u32) {
        let sid = self.stors.iter().flatten().find(|st| st.handle == handle).map(|st| st.id).expect("handle");
        self.set_part_state(sid, slot, part, to);
        self.stors[sid.0 as usize].as_mut().unwrap().slots[slot].jobs[part] = job;
    }

    fn h_stor(&self, handle: u32) -> Option<&Stor> {
        if handle == 0 {
            return None;
        }
        self.stors.iter().flatten().find(|st| st.handle == handle && !st.removed && !st.told)
    }

    /// The storage by handle, which survives the reuse of a `TexId` after `remove()` (flags: `HS_*`).
    pub fn stor_of_handle(&self, tid: u32, handle: u32) -> (Option<StorId>, u32) {
        if handle == 0 {
            return (None, 0);
        }
        let mut fl = 0;
        match self.ids.get(tid as usize).filter(|e| e.stor.is_some()) {
            Some(e) if e.handle == handle => {
                let sid = e.stor.unwrap_or(StorId(0));
                if let Some(st) = self.stor(sid).filter(|st| !st.told) {
                    return (Some(sid), if st.removed { HS_REMOVED } else { 0 });
                }
            }
            Some(_) => fl |= HS_REUSED,
            None => fl |= HS_FREED,
        }
        for (i, o) in self.stors.iter().enumerate().skip(1) {
            if let Some(st) = o.as_ref().filter(|st| st.handle == handle && !st.told) {
                return (Some(StorId(i as u32)), fl | HS_SCANNED | if st.removed { HS_REMOVED } else { 0 });
            }
        }
        (None, fl)
    }

    /// `twin_info` by handle; removed storages are found until they are told gone.
    pub fn twin_info_h(&self, tid: u32, handle: u32) -> (Option<CohTwinInfo>, u32) {
        let (sid, fl) = self.stor_of_handle(tid, handle);
        (sid.and_then(|s| self.stor(s)).map(Self::stor_info), fl)
    }

    fn stor_info(st: &Stor) -> CohTwinInfo {
        let l = &st.layout;
        let mut t = CohTwinInfo {
            va: l.va,
            bytes: l.bytes,
            plane_at: l.plane_at,
            plane_bytes: l.plane_bytes,
            meta_at: l.meta_at,
            meta_bytes: l.meta_bytes,
            handle: st.handle,
            stencil: st.stencil,
            mode: l.mode,
            dim: l.dim,
            width: l.width,
            height: l.height,
            depth: l.depth,
            levels: l.levels,
            slices: l.slices,
            format: l.format,
            planes: u32::from(l.planes),
            nmeta: u32::from(l.nmeta),
            family: u32::from(l.family),
            plane0_e: u32::from(l.plane0_e),
            plane0_block: u32::from(l.plane0_block),
            writable: u32::from(st.writable),
            gpu_lost: u32::from(st.gpu_lost),
            sparse_first_tail: u32::MAX,
            ntex: st.tex_ids.len() as u32,
            nslots: st.slots.len() as u32,
            ..CohTwinInfo::default()
        };
        for sl in &st.slots {
            for &p in &sl.state {
                match p {
                    PartState::Cpu => t.n_cpu += 1,
                    PartState::Gpu => t.n_gpu += 1,
                    PartState::Both => t.n_both += 1,
                    PartState::Stale => t.n_stale += 1,
                    PartState::Meta => t.n_meta += 1,
                    PartState::None => {}
                }
            }
        }
        t
    }

    pub fn all_live_tex_ids(&self) -> Vec<u32> {
        self.ids
            .iter()
            .enumerate()
            .skip(1)
            .filter_map(|(i, e)| e.stor.map(|_| i as u32))
            .collect()
    }

    pub fn dead_ranges(&self) -> Vec<(u64, u64)> {
        self.dead
            .iter()
            .filter_map(|&sid| self.stor(sid).map(|s| (s.layout.va, s.layout.bytes)))
            .collect()
    }

    /// Checks the structure, for tests.
    pub fn assert_invariants(&self) {
        let mut parts_both = 0u64;
        let mut parts_cpu = 0u64;
        let mut parts_gpu = 0u64;
        let mut expected_by_page: HashMap<u32, Vec<(StorId, u32)>> = HashMap::new();
        let mut expected_demat = 0usize;
        for (idx, st_opt) in self.stors.iter().enumerate().skip(1) {
            let Some(st) = st_opt else { continue };
            assert_eq!(st.id.0 as usize, idx);
            let actual_mapped = st.slots.iter().filter(|sl| sl.page.is_some()).count() as u32;
            assert_eq!(
                st.mapped_slots, actual_mapped,
                "stor {:?} mapped_slots mismatch",
                st.id
            );
            let demat_elig = Self::classify_demat_kind(st).is_some();
            assert_eq!(
                self.demat_cands.contains(&st.id),
                demat_elig,
                "stor {:?} demat_cands mismatch",
                st.id
            );
            if demat_elig {
                expected_demat += 1;
            }
            let mut gpu_left = 0u32;
            let mut st_both = 0u32;
            let mut st_cpu = 0u32;
            let mut st_mapped_cpu = 0u32;
            let mut st_gpu = 0u32;
            let mut st_stale = 0u32;
            for (si, sl) in st.slots.iter().enumerate() {
                if let Some(pg) = sl.page {
                    expected_by_page.entry(pg).or_default().push((st.id, si as u32));
                }
                for p in 0..4usize {
                    match sl.state[p] {
                        PartState::Both => {
                            parts_both += 1;
                            st_both += 1;
                        }
                        PartState::Cpu => {
                            parts_cpu += 1;
                            st_cpu += 1;
                            if sl.page.is_some() {
                                st_mapped_cpu += 1;
                            }
                        }
                        PartState::Gpu => {
                            parts_gpu += 1;
                            st_gpu += 1;
                            if st.removed && sl.page.is_some() {
                                gpu_left += 1;
                            }
                        }
                        PartState::Stale => {
                            st_stale += 1;
                        }
                        _ => {}
                    }
                    if sl.state[p] != PartState::Cpu {
                        assert_eq!(sl.snap[p], 0, "non-Cpu part retains snap");
                    }
                    if sl.state[p] == PartState::Stale || sl.state[p] == PartState::None {
                        assert_eq!(sl.merge[p], 0, "Stale/None part retains merge");
                    }
                }
            }
            assert_eq!(st.n_both, st_both, "stor {:?} n_both mismatch", st.id);
            assert_eq!(st.n_cpu, st_cpu, "stor {:?} n_cpu mismatch", st.id);
            assert_eq!(st.mapped_cpu, st_mapped_cpu, "stor {:?} mapped_cpu mismatch", st.id);
            assert_eq!(st.n_gpu, st_gpu, "stor {:?} n_gpu mismatch", st.id);
            assert_eq!(st.n_stale, st_stale, "stor {:?} n_stale mismatch", st.id);
            if st.removed {
                assert_eq!(st.left, gpu_left, "removed stor {:?} left mismatch", st.id);
                assert!(st.tex_ids.is_empty());
            } else {
                assert!(!st.tex_ids.is_empty());
            }
        }
        assert_eq!(self.demat_cands.len(), expected_demat);
        for st in self.stors.iter().flatten() {
            let actual_shared = st
                .slots
                .iter()
                .filter(|sl| {
                    sl.page
                        .and_then(|pg| expected_by_page.get(&pg))
                        .map(|v| v.len() >= 2)
                        .unwrap_or(false)
                })
                .count() as u32;
            assert_eq!(
                st.shared_page_slots, actual_shared,
                "stor {:?} shared_page_slots mismatch",
                st.id
            );
        }
        assert_eq!(parts_both, self.counts.parts_both);
        assert_eq!(parts_cpu, self.counts.parts_cpu);
        assert_eq!(parts_gpu, self.counts.parts_gpu);
        assert_eq!(self.by_page.len(), expected_by_page.len());
        let mut expected_words: HashMap<usize, u64> = HashMap::new();
        for (pg, mut exp) in expected_by_page {
            let mut got = self.by_page.get(&pg).cloned().unwrap_or_default();
            exp.sort_by_key(|&(s, i)| (s.0, i));
            got.sort_by_key(|&(s, i)| (s.0, i));
            assert_eq!(got, exp, "by_page mismatch on page {}", pg);
            if (pg as usize) < COVERED_PAGES {
                *expected_words.entry((pg as usize) >> 6).or_insert(0) |= 1u64 << ((pg as usize) & 63);
            }
        }
        for (w, &mask) in &expected_words {
            let got = self.covered_bits[*w].load(Ordering::Acquire);
            assert_eq!(got & mask, mask, "covered_bits missing bit in word {}", w);
        }
    }
}
