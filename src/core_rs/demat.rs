// Dematerialization: which textures can give their storage back because it can be made again from guest memory.

use super::coherence::{Coherence, PartState, Stor, StorId};

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum DematKind {
    /// Read-only, no page mapped, nothing newer in the texture.
    UnmappedRo = 0,
    /// Writable, no page mapped, nothing newer in the texture.
    UnmappedWr = 1,
    /// Mapped, but every part is stale.
    SupersededStale = 2,
}

impl Coherence {
    #[inline]
    pub(super) fn classify_demat_kind(st: &Stor) -> Option<DematKind> {
        if st.removed
            || st.gpu_lost
            // The texture of a SharedLinear storage is guest memory, so there is nothing to drop; a flipped one keeps
            // its texture until the host has swapped in the private one (`sl_detach_done`).
            || st.rep == super::coherence::Representation::SharedLinear
            || st.sl_detach_pending
            || st.handle == 0
            || st.stencil != 0
            || st.layout.bytes < 4096
            || st.n_gpu != 0
            || st.n_both != 0
        {
            return None;
        }
        if st.mapped_slots == 0 {
            return Some(if st.writable {
                DematKind::UnmappedWr
            } else {
                DematKind::UnmappedRo
            });
        }
        if st.n_stale > 0 && st.mapped_cpu == 0 {
            return Some(DematKind::SupersededStale);
        }
        None
    }

    #[inline]
    pub(super) fn sync_demat_membership(&mut self, sid: StorId) {
        let eligible = self
            .stor(sid)
            .and_then(Self::classify_demat_kind)
            .is_some();
        if eligible {
            self.demat_cands.insert(sid);
        } else {
            self.demat_cands.remove(&sid);
            if let Some(st) = self.stor_mut(sid) {
                st.idle_since_sweep = 0;
            }
        }
    }

    /// For a writable superseded texture: every mapped stale part must have a newer alias that the GPU wrote or can
    /// write. A read-only sibling at the same address that only read the bytes back doesn't count.
    fn writable_superseded_by_writer(&self, sid: StorId) -> bool {
        let Some(st) = self.stor(sid) else {
            return false;
        };
        let mut saw_mapped_stale = false;
        for (si, sl) in st.slots.iter().enumerate() {
            if sl.page.is_none() {
                continue;
            }
            for p in 0..4usize {
                if sl.state[p] == PartState::Stale {
                    saw_mapped_stale = true;
                    if !self.newer_alias(sid, si, p) {
                        return false;
                    }
                }
            }
        }
        saw_mapped_stale
    }

    pub fn demat_check_cand_kind(&mut self, sid: StorId) -> Option<(u32, DematKind)> {
        let (handle, kind, writable) = {
            let st = self.stor_mut(sid)?;
            st.demat_queued = false;
            if st.queued != 0 || st.pins != 0 {
                return None;
            }
            let kind = Self::classify_demat_kind(st)?;
            (st.handle, kind, st.writable)
        };
        if writable && kind == DematKind::SupersededStale && !self.writable_superseded_by_writer(sid) {
            return None;
        }
        Some((handle, kind))
    }

    /// All storages that can be dematerialized now: unmapped ones after a short grace, superseded ones after
    /// `grace_sweeps`.
    pub fn demat_sweep_cands(&mut self, grace_sweeps: u64) -> Vec<(StorId, u32, DematKind)> {
        self.sweep_tick = self.sweep_tick.wrapping_add(1).max(1);
        let tick = self.sweep_tick;
        // The sweep also ticks the GPU-idle clock.
        self.tick_gpu_idle_clock();
        if self.demat_cands.is_empty() {
            return Vec::new();
        }
        let sids: Vec<StorId> = self.demat_cands.iter().copied().collect();
        let mut out = Vec::new();
        for sid in sids {
            let (handle, kind, writable, idle_since) = {
                let Some(st) = self.stor_mut(sid) else { continue };
                if st.queued != 0 || st.pins != 0 {
                    st.idle_since_sweep = 0;
                    continue;
                }
                let Some(kind) = Self::classify_demat_kind(st) else {
                    st.idle_since_sweep = 0;
                    continue;
                };
                (st.handle, kind, st.writable, st.idle_since_sweep)
            };
            if writable && kind == DematKind::SupersededStale && !self.writable_superseded_by_writer(sid) {
                if let Some(st) = self.stor_mut(sid) {
                    st.idle_since_sweep = 0;
                }
                continue;
            }
            match kind {
                DematKind::UnmappedRo | DematKind::UnmappedWr => {
                    let unmap_grace = if grace_sweeps >= 4 {
                        2
                    } else {
                        grace_sweeps.min(1)
                    };
                    let since = if idle_since == 0 {
                        if let Some(st) = self.stor_mut(sid) { st.idle_since_sweep = tick; }
                        tick
                    } else {
                        idle_since
                    };
                    if tick >= since.saturating_add(unmap_grace) {
                        out.push((sid, handle, kind));
                    }
                }
                DematKind::SupersededStale => {
                    let since = if idle_since == 0 {
                        if let Some(st) = self.stor_mut(sid) { st.idle_since_sweep = tick; }
                        tick
                    } else {
                        idle_since
                    };
                    if tick >= since.saturating_add(grace_sweeps) {
                        out.push((sid, handle, kind));
                    }
                }
            }
        }
        out
    }

    pub(super) fn maybe_queue_unmap_demat(&mut self, sid: StorId, demat_cands: &mut Vec<StorId>) {
        if let Some(st) = self.stor_mut(sid) {
            if st.mapped_slots == 0 && !st.removed && !st.gpu_lost
                && st.handle != 0 && st.stencil == 0 && st.layout.bytes >= 4096
                && st.n_gpu == 0 && st.n_both == 0 && !st.demat_queued
            {
                st.demat_queued = true;
                demat_cands.push(sid);
            }
        }
    }

    pub(super) fn clear_gpu_lost_if_clean(&mut self, sid: StorId, require_gpu: bool) {
        let cleared = self.stor_mut(sid).is_some_and(|st| {
            if st.gpu_lost && st.n_stale == 0 && (!require_gpu || st.n_gpu > 0) {
                st.gpu_lost = false;
                st.idle_since_sweep = 0;
                true
            } else {
                false
            }
        });
        if cleared { self.sync_demat_membership(sid); }
    }

    pub(super) fn revive_gpu_lost(&mut self, sid: StorId) {
        let Some((nslots, n_both)) = self.stor(sid).filter(|s| s.gpu_lost).map(|s| (s.slots.len(), s.n_both)) else {
            return;
        };
        if n_both > 0 {
            for i in 0..nslots {
                for p in 0..4usize {
                    if self.stor(sid).unwrap().slots[i].state[p] == PartState::Both {
                        self.set_part_state(sid, i, p, PartState::Stale);
                    }
                }
            }
        }
        if let Some(st) = self.stor_mut(sid) {
            st.gpu_lost = false;
            st.idle_since_sweep = 0;
        }
        self.sync_demat_membership(sid);
    }

    pub fn mark_dematerialized(&mut self, sid: StorId) {
        let (nslots, n_both) = match self.stor_mut(sid) {
            Some(st) if !st.removed => {
                st.gpu_lost = true;
                for sl in &mut st.slots { sl.aged = 0; }   // the texture's bytes are gone
                st.idle_since_sweep = 0;
                (st.slots.len(), st.n_both)
            }
            _ => return,
        };
        self.demat_cands.remove(&sid);
        if n_both > 0 {
            for i in 0..nslots {
                for p in 0..4usize {
                    if self.stor(sid).unwrap().slots[i].state[p] == PartState::Both {
                        self.set_part_state(sid, i, p, PartState::Stale);
                    }
                }
            }
        }
    }
}
