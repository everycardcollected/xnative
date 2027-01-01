// The state machine that keeps guest memory and the textures made from it (their "twins") coherent. Part of `XnRa`.
// - `tex_jobs.rs`: tiled layout, RDNA2 equations, conversion jobs, tiles of sparse BC textures.
// - `demat.rs`: which twins can give their storage back.
// - `coh_snap.rs`: holder lists, 16 KiB snapshots, byte diff.
// - `coh_diag.rs`: counters, queries for diagnostics, lookups by handle, invariants.
// Never calls into C. C carries out the returned marks and ranges after it has let go of the mutex.

use std::collections::VecDeque;
use std::sync::atomic::{AtomicU32, AtomicU64, AtomicU8, Ordering};
use std::sync::Arc;

use super::coh_diag::SlotHist;
pub use super::coh_diag::{
    CohBreakdown, CohCounts, CohProbeInfo, CohTwinInfo, HPart, HS_FREED, HS_REMOVED, HS_REUSED,
    HS_SCANNED,
};
pub use super::coh_diag::StorDiag;
use super::tex_jobs::{area_norm, CohArea, CohWrote};
use super::coh_snap::{FastMap, FastSet, SmallHolders, SnapPool};
pub use super::demat::DematKind;
pub use super::tex_jobs::{
    CohConvertJob, CohLayout, CohRawCommitItem, CohTexAll, CohTexLevel, CohTexPlane,
};

pub const MEM_PAGE: u64 = 65536;
pub const PART_BYTES: u64 = 16384;
pub const MEM_NONE: u32 = u32::MAX;
pub const MEM_R: u8 = 1;
pub const MEM_W: u8 = 2;
pub const MEM_RW: u8 = MEM_R | MEM_W;

/// Flags of `readback_scope` (XN_COH_RB_* in include/xn_ra.h, EXEC_RB_* in include/exec.h).
pub const RB_SCOPE_UNKNOWN: u32 = 1;
pub const RB_SCOPE_ALIAS: u32 = 2;
/// A storage with some of the same bytes is reached through another guest page: the readback must wait for every
/// conversion in flight, because their test for overlap compares guest addresses and can't see the alias.
pub const RB_SCOPE_ALIAS_VA: u32 = 8;
/// A CPU readback takes every other clean `Gpu` part of the same storage with it when the storage is at most this big, so
/// sequential reads of a small readback texture cost one GPU drain and not 100 or more.
pub const READBACK_COALESCE_MAX_STOR_BYTES: u64 = 4 * 1024 * 1024;
/// At most this many parts per readback.
const READBACK_COALESCE_MAX_ITEMS: usize = 256;

/// Bitset of covered pages, read without a lock: 256 KiB for 2,097,152 physical pages of 64 KiB (128 GiB).
pub const COVERED_WORDS: usize = 32_768;
pub const COVERED_PAGES: usize = COVERED_WORDS * 64;
pub const MAX_IDS: usize = 1 << 20;
pub const MAX_ALIVE: u32 = 262_144;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum PartState { None = 0, Both = 1, Cpu = 2, Gpu = 3, Stale = 4, Meta = 5 }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum SettleWhen { Sync = 0, Map = 2 }

/// How a storage's texture relates to guest memory.
/// - `PrivateTwin`: a separate Metal texture. The part states say which side is newer, conversion jobs move the bytes.
/// - `SharedLinear`: the Metal texture IS the guest bytes (a linear texture over the extent's buffer, `execTextureShared`).
///   It never has jobs. Its part states only say who may access: `Gpu` = a GPU write may be pending (no CPU access until its
///   producers have ended), `Cpu` = the CPU may have written since the last sync (protected again there), `Both` = readable.
///   The CPU must never write bytes that GPU work in flight may still read through the shared texture.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Representation { PrivateTwin = 0, SharedLinear = 1 }

/// Indices of `sl_stats` ([SHARED_LIN]).
pub const SL_STORS: usize = 0;          // storages made SharedLinear
pub const SL_UPLOADS_SKIPPED: usize = 1; // Cpu parts settled to Both with no upload job
pub const SL_EXPORTS_SKIPPED: usize = 2; // Gpu parts granted after a wait for the producers, with no readback job
pub const SL_WAIT_READ: usize = 3;      // SharedWait results for a read fault
pub const SL_WAIT_WRITE: usize = 4;     // SharedWait results for a write fault (writers and/or readers)
pub const SL_WG_RETRY: usize = 5;       // waits whose storage was marked again meanwhile (stays Gpu, retried)
pub const SL_DONE_MARKS: usize = 6;     // marks of finished writers that left the parts Both (tag 3, own slot, ticket ended)
pub const SL_PENDING_MARKS: usize = 7;  // writer marks that protected (Gpu) a SharedLinear storage
pub const SL_RAW_KEEP: usize = 8;       // raw GPU writes over SharedLinear bytes (state kept: same memory)
pub const SL_TO_PRIVATE: usize = 9;     // SharedLinear -> PrivateTwin transitions (remap / unmap / host request)
pub const SL_OLDS_SKIPPED: usize = 10;  // alias activation olds of a SharedLinear storage (wait, no job)
pub const SL_FAILED: usize = 11;        // a producer waited for had failed or was recovered
/// CPU stores into a GPU-visible (Both or Gpu) SharedLinear storage's own bytes, or an unknown range, that waited for the
/// readers in flight and flipped it to PrivateTwin.
pub const SL_CPU_WRITE_TO_PRIVATE: usize = 12;
/// CPU reads of SharedLinear bytes done by hand that left a Gpu PrivateTwin in the same 16 KiB part protected, without
/// export.
pub const SL_NBR_PT_READ_SKIPPED: usize = 13;
/// CPU stores done by hand beside a SharedLinear storage's bytes in the same 16 KiB part: no grant, no wait, no flip.
pub const SL_NBR_WRITE_BYHAND: usize = 14;
/// Without `sl_direct_read`: Gpu parts that a finished writer (with no newer one pending) settled back to Both.
pub const SL_DONE_SETTLED: usize = 15;
/// With `sl_direct_read`: writer marks that left MEM_R on the parts.
pub const SL_DIRECT_MARKS: usize = 16;
/// Gpu parts whose MEM_R was taken away because their storage flipped to PrivateTwin.
pub const SL_FLIP_REVOKES: usize = 17;
/// CPU stores into a GPU-visible SharedLinear storage's own bytes that waited for the readers and left it SharedLinear.
pub const SL_CPU_WRITE_KEPT: usize = 18;
/// CPU stores done by hand in a 16 KiB part that also holds a disjoint Gpu PrivateTwin, which stayed protected and was
/// not exported.
pub const SL_NBR_PT_WRITE_SKIPPED: usize = 19;
pub const SL_NSTATS: usize = 20;

/// Default of `sl_keep_on_write`: a SharedLinear storage flips to PrivateTwin on its Nth episode of CPU writes
/// to its own bytes (the stores between two syncs that protect it again). A texture the CPU streams every frame soon
/// flips; one that is written a few times at boot stays SharedLinear.
pub const SL_KEEP_ON_WRITE_DEFAULT: u32 = 8;

/// Write-backs of texture bytes that no draw, clear, copy or shader wrote. Such a write-back can put an old level over what
/// the game wrote there since. The first three are what a mark for the whole texture would have caused; they no longer happen.
/// Found at a CPU store into the part (a read of it is not seen: the part stays readable),
pub const UNDRAWN_STORE: usize = 0;
/// at a GPU command that reads the memory by address,
pub const UNDRAWN_RAW_READ: usize = 1;
/// and at such a command in the batch that draws the texture.
pub const UNDRAWN_IN_BATCH: usize = 2;
/// These do happen: the part is `Gpu` only because the texture was created or activated (an aliasing barrier).
pub const UNDRAWN_ACTIVATED: usize = 3;
pub const UNDRAWN_KINDS: usize = 4;
pub const UNDRAWN_NAMED: usize = 16;

/// One of the first 16 of each run. `levels`: the levels that lie in these bytes, a bit each.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohUndrawn {
    pub va: u64, pub bytes: u64, pub frame: u64,
    pub kind: u32, pub handle: u32, pub levels: u32, pub format: u32, pub width: u32, pub height: u32,
}

/// `n` and `bytes` by kind.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct Undrawn {
    pub n: [u64; UNDRAWN_KINDS], pub bytes: [u64; UNDRAWN_KINDS],
    pub named: [CohUndrawn; UNDRAWN_NAMED], pub nnamed: u32, pub _pad: u32,
    pub frame: u64,
}

/// [HUNT] (include/xn_hunt.h), read by `xn_coh_hunt`: how often, and where the last time.
pub static HUNT: [[AtomicU64; 2]; 2] = [const { [const { AtomicU64::new(0) }; 2] }; 2];
/// A late report of a store takes the claim from a texture that was drawn after it.
pub const HUNT_LATE_OVER: usize = 0;
/// A read-only texture is dropped with its memory while a descriptor row still names it.
pub const HUNT_ROW_LEFT: usize = 1;
/// The look for late reports walks all textures of a page under the core's lock, for about 5,000 parts a picture in play:
/// it ends with the first 1,000.
fn hunt_open(kind: usize) -> bool { HUNT[kind][0].load(Ordering::Relaxed) < 1000 }
pub fn hunt(kind: usize, va: u64) {
    HUNT[kind][1].store(va, Ordering::Relaxed);
    HUNT[kind][0].fetch_add(1, Ordering::Relaxed);
}

/// Indices of `pt_stats`. A GPU write mark on a `Cpu` PrivateTwin part with a CPU-store snapshot: merged, now `Gpu`.
pub const PT_CPU_MARK_MERGED: usize = 0;
/// ... without a snapshot (the CPU's bytes cover the part's span): stays `Cpu`.
pub const PT_CPU_MARK_NOSNAP: usize = 1;
/// Remaps of a mapped `Gpu` PrivateTwin part whose bytes were exported to the OLD page first.

pub const PT_REMAP_EXPORTS: usize = 2;
/// ... where no export was possible (old page unmapped, or no handle): the bytes are dropped.
pub const PT_REMAP_LOST: usize = 3;
/// Pending CPU merges of such a `Gpu` part uploaded by the next sync (the part stays `Gpu`).
pub const PT_CPU_MARK_SYNCED: usize = 4;
/// Writable PrivateTwins taken over by the CPU and retired by `sync_begin_with_filter` (gate: `cpu_taken_stor_ok`).
pub const PT_CPU_TAKEN_RETIRED: usize = 5;
/// ... revived by a GPU use, a descriptor row or pin, or a lost gate: their `Cpu` slots are queued again, so the same
/// sync settles them before any GPU work it orders.
pub const PT_CPU_TAKEN_REVIVED: usize = 6;
/// ... slot settles skipped while retired; each would have given merge or upload jobs.
pub const PT_CPU_TAKEN_SKIPPED: usize = 7;
/// Merged parts whose diff runs were joined, and the runs (jobs) saved by it.
pub const PT_MERGE_COALESCED: usize = 8;
pub const PT_MERGE_RUNS_SAVED: usize = 9;
/// Indices 0..5 are fixed by the C side (`XN_COH_PT_NSTATS = 5`; `xn_coh_pt_stats` copies `min(cap, PT_NSTATS)`): only
/// append.
pub const PT_NSTATS: usize = 10;

#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub struct StorId(pub u32); // 1-based (0 = invalid)

impl StorId {
    pub const INVALID: StorId = StorId(0);
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohMark { pub page: u32, pub part: u8, pub right: u8 }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohChange {
    pub stor_id: StorId,
    pub slot_idx: u32,
    pub page: u32,
    pub handle: u32,
    pub stencil: u32,
    pub parts: u8,
    pub merges: u8,
    pub span_lo: [u64; 4],
    pub span_hi: [u64; 4],
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohGone { pub handle: u32, pub stencil: u32, pub after_ticket: u64 }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohTouchItem {
    pub stor_id: StorId,
    pub slot_idx: u32,
    pub page: u32,
    pub part: u8,
    pub stor_va: u64,
    pub lo: u64,
    pub hi: u64,
    pub write_gen: u64,
    pub has_merge: bool,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohOldItem {
    pub stor_id: StorId,
    pub slot_idx: u32,
    pub page: u32,
    pub part: u8,
    pub lo: u64,
    pub hi: u64,
    pub has_merge: bool,
}

#[derive(Debug)]
pub enum TouchBeginResult {
    ByHand,
    MetadataFault,
    WaitTurn,
    Done { has_dead: bool, grant_mask: u8 },
    Readback { items: Vec<CohTouchItem> },
    /// The SharedLinear holders of the faulting part need only order, no conversion. The host waits for the producers of
    /// `items` (`execProducerFrontier`; with `readers`, for every ticket in flight that may read them too), calls
    /// `touch_shared_done` and retries.
    SharedWait { items: Vec<CohTouchItem>, readers: bool },
}

#[derive(Debug)]
pub enum CurrentBeginResult {
    WaitTurn,
    Ready { marks: Vec<CohMark>, olds: Vec<CohOldItem> },
}

const DRAWN_AREAS: usize = 64;

/// Bytes [lo, hi) of a storage, from its first byte, that memory has newer though the storage claims the part.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(super) struct RawOver {
    pub(super) lo: u64,
    pub(super) hi: u64,
    /// The queue position of the write. A draw behind it takes back what it covers.
    pub(super) at: u64,
    /// Drawn behind it, so not to be uploaded. By levels and slices, since those of a mip tail share their bytes.
    pub(super) not: Vec<CohArea>,
    /// Its upload was handed out by a readback or a sync.
    pub(super) given: bool,
    /// The executor has the upload, at this queue position or before (0: not yet). The range stays until that has run: an
    /// export in front of a page edit is made when the edit runs, and that may be before the upload.
    pub(super) put_at: u64,
    pub(super) handed: bool,
}

#[derive(Copy, Clone, Debug)]
pub(super) struct CohSlot {
    pub(super) va: u64,
    pub(super) page: Option<u32>,
    pub(super) holds: [PartState; 4],
    pub(super) span_lo: [u64; 4],
    pub(super) span_hi: [u64; 4],
    pub(super) state: [PartState; 4],
    pub(super) jobs: [u32; 4],
    pub(super) snap: [u32; 4],
    pub(super) merge: [u32; 4],
    pub(super) busy: u8,
    pub(super) marking: u8,
    pub(super) todo: bool,
    pub(super) h: SlotHist,
    pub(super) by_hand_hits: [u8; 4],
    /// SharedLinear parts whose GPU readers in flight were waited for before a CPU write: a write fault on such a `Both`
    /// part needs no second wait. Cleared when the part is protected again (settle, GPU write mark).
    pub(super) sl_wr_ok: u8,
    /// Parts of a flipped storage whose wait for readers began after the swap of its texture (`sl_wait_begin`): when it
    /// completes (`touch_shared_done`), the old readers are gone.
    pub(super) sl_old_arm: u8,
    /// `sl_faulted_mask`: parts that themselves faulted on a CPU write since the last `settle_slot`, without siblings that were
    /// granted along with them.
    /// `sl_settled_mask`: parts that faulted so and were then settled `Cpu -> Both` in the current episode of CPU writes. Writing
    /// such a part again counts as a new episode (a texture the CPU streams). The later parts of one long memset don't have the bit,
    /// even if a sync ran in the middle of it, so they stay in the same episode.
    pub(super) sl_faulted_mask: u8,
    pub(super) sl_settled_mask: u8,
    /// `Gpu` parts whose `merge` is the CPU-store snapshot that a GPU write mark found (`cpu_part_take_gpu`). It belongs
    /// to the part's next readback, not to the sync (`handed_done` keeps it). Cleared when the part leaves `Gpu`.
    pub(super) gmerge: u8,
    /// Parts whose `merge` came from a CPU-store snapshot of a `Both` part, when twin and guest were equal. Only these
    /// may be uploaded with gaps closed (`merge_coalesce_ok`). Cleared when `merge` is replaced or dropped or the GPU
    /// writes the part.
    pub(super) merge_coal: u8,
    /// Parts with an entry in `Coherence::raw_over`: the surface claims the part (`Gpu`), but a command has written some
    /// of its bytes by address since.
    pub(super) rawm: u8,
    /// Only while `count_undrawn`. `spared`: parts a GPU write mark left alone because it wrote other levels or slices; a mark
    /// for the whole texture would have made them `Gpu`. `begun`: parts that are `Gpu` since the texture was created or activated, nothing drawn yet.
    /// Any change of state clears both.
    pub(super) spared: u8,
    pub(super) begun: u8,
    /// `Stale` parts whose texture still has every byte as it was when the part became outdated. Not so when CPU stores or an
    /// upload were still due then, a command wrote there by address since, or the texture was freed: `owe` then uploads more.
    pub(super) aged: u8,
    /// Per part, the ticket that last brought its bytes to guest memory. An export waits for every ticket before its own that may have
    /// written the texture, so what those say later about the part is no news (`gpu_wrote_ended`). 0: never.
    pub(super) home: [u64; 4],
}

/// Bytes [lo, hi) of a storage, from its first byte, that the CPU stored while the part was `Stale` beside newer GPU bytes
/// (`Coherence::owed`). `new`: not handed out yet; `given`: the sync has them and emits their upload under the same lock.
#[derive(Clone, Debug, Default)]
pub(super) struct Owed {
    pub(super) new: Vec<(u64, u64)>,
    pub(super) given: Vec<(u64, u64)>,
}

/// More separate ranges than this in one part: the store waits as before.
pub(super) const OWED_MAX: usize = 32;

/// Adds [lo, hi); what touches it becomes one range. False: no room, nothing changed.
pub(super) fn owed_add(v: &mut Vec<(u64, u64)>, mut lo: u64, mut hi: u64) -> bool {
    if v.len() >= OWED_MAX && !v.iter().any(|r| r.0 <= hi && lo <= r.1) { return false; }
    v.retain(|r| {
        if r.0 > hi || lo > r.1 { return true; }
        lo = lo.min(r.0);
        hi = hi.max(r.1);
        false
    });
    v.push((lo, hi));
    true
}

/// `Coherence::stale_n`: stores beside newer GPU bytes that did not wait,
pub const STALE_LEFT: usize = 0;
/// ranges of them handed to an upload,
pub const STALE_UPLOADED: usize = 1;
/// parts uploaded whole, because no GPU claim was left on them at the sync.
pub const STALE_WHOLE: usize = 2;
/// From here on: CPU stores that had to wait for the GPU, by reason: may not be done by hand,
pub const STORE_WAIT_NO_HAND: usize = 3;
/// touches metadata,
pub const STORE_WAIT_META: usize = 4;
/// touches bytes only a private twin has,
pub const STORE_WAIT_TWIN: usize = 5;
/// touches an up-to-date texture that shares bytes with a newer one,
pub const STORE_WAIT_BOTH: usize = 6;
/// the same with an outdated one (switched off, a shared one, or no room in `owed`),
pub const STORE_WAIT_STALE: usize = 7;
/// touches a SharedLinear texture itself,
pub const STORE_WAIT_OWN: usize = 8;
/// anything else.
pub const STORE_WAIT_OTHER: usize = 9;
pub const STALE_NSTATS: usize = 10;

/// Adds `r`; what touches it becomes one range (the later position, and not handed out).
pub(super) fn raw_add(v: &mut Vec<RawOver>, mut r: RawOver) {
    v.retain(|o| {
        if o.lo > r.hi || r.lo > o.hi || ((o.at != r.at || o.not != r.not) && !(r.not.is_empty() && r.lo <= o.lo && o.hi <= r.hi)) { return true; }
        r.lo = r.lo.min(o.lo);
        r.hi = r.hi.max(o.hi);
        false
    });
    v.push(r);
}

impl CohSlot {
    fn new(va: u64, page: Option<u32>, layout: &CohLayout) -> Self {
        let (mut holds, mut span_lo, mut span_hi) = ([PartState::None; 4], [0u64; 4], [0u64; 4]);
        for p in 0..4usize {
            let (h, lo, hi) = layout.holds_and_span(va, p);
            holds[p] = h;
            span_lo[p] = lo;
            span_hi[p] = hi;
        }
        Self {
            va, page, holds, span_lo, span_hi,
            state: [PartState::None; 4], jobs: [0; 4], snap: [0; 4], merge: [0; 4],
            busy: 0, marking: 0, todo: false,
            h: SlotHist::new(), by_hand_hits: [0; 4], sl_wr_ok: 0, sl_old_arm: 0, sl_faulted_mask: 0, sl_settled_mask: 0, gmerge: 0,
            merge_coal: 0, spared: 0, begun: 0, aged: 0, rawm: 0, home: [0; 4],
        }
    }

    #[inline]
    pub(super) fn part_va(&self, part: usize) -> u64 { self.va + (part as u64) * PART_BYTES }

    #[inline]
    pub(super) fn span_in_page(&self, stor_va: u64, part: usize) -> (u64, u64) {
        (
            self.span_lo[part].wrapping_add(stor_va).wrapping_sub(self.va),
            self.span_hi[part].wrapping_add(stor_va).wrapping_sub(self.va),
        )
    }

    #[inline]
    pub(super) fn overlaps_in_page(&self, stor_va: u64, part: usize, lo_off: u64, hi_off: u64) -> bool {
        if self.span_lo[part] >= self.span_hi[part] { return false; }
        let pva = self.part_va(part);
        if pva + PART_BYTES <= stor_va { return false; }
        let (slo, shi) = self.span_in_page(stor_va, part);
        slo < hi_off && lo_off < shi
    }
}

#[derive(Clone, Debug)]
pub struct Stor {
    pub id: StorId,
    pub layout: CohLayout,
    pub tex_all: Option<Box<CohTexAll>>,
    pub tex_ids: Vec<u32>,
    pub handle: u32,
    pub stencil: u32,
    pub mapped_slots: u32,
    pub mapped_cpu: u32,
    pub n_cpu: u32,
    pub n_stale: u32,
    pub n_gpu: u32,
    pub n_both: u32,
    pub shared_page_slots: u32,
    pub queued: u32,
    pub pins: u32,
    pub left: u32,
    pub after: u64,
    pub write_gen: u64,
    pub writable: bool,
    pub removed: bool,
    pub told: bool,
    pub last_wrote_src: u8,
    /// The queue position (exec arrival) of the newest list that drew this storage (tag 1 marks): the whole of it, and
    /// single levels or slices since. At most `DRAWN_AREAS`; what is pushed out counts as the whole.
    pub(super) drawn_at: u64,
    pub(super) drawn: Vec<(CohArea, u64)>,
    pub demat_queued: bool,
    pub gpu_lost: bool,
    pub idle_since_sweep: u64,
    pub announced_seq: u64,
    /// The exec arrival counter read AFTER the writing item was put, the largest over all GPU write marks of this
    /// storage: every tracked GPU write to it is in an item with arrival <= `rb_epoch`. 0 = never stamped. A readback can
    /// wait for just these.
    pub rb_epoch: u64,
    /// A part became `Gpu` without an epoch (state at add or activate, promoted snapshot, unstamped write). Cleared only
    /// when no part is `Gpu`.
    pub rb_poison: bool,
    /// SharedLinear only for a new storage the host asked for (texAddEx TEX_ADD_SHARED_LINEAR); a join never changes it.
    pub rep: Representation,
    /// Flipped to PrivateTwin, but the host has not swapped the texture for a private one yet (`sl_detach_done`): until
    /// then the storage is not settled and gets no upload job.
    pub sl_detach_pending: bool,
    /// A finished writer had failed (`gpu_wrote_done_sl_ex`): the next SharedWait reports it.
    pub(crate) sl_failed: bool,
    /// Was SharedLinear once. A failed writer of its old texture is reported by `sl_note_failed`, because PrivateTwin
    /// readbacks report nothing.
    pub(crate) sl_was: bool,
    /// Flipped to PrivateTwin, and tickets committed before the swap may still read the OLD texture, which is guest
    /// memory. A CPU store into its Both bytes, or a write grant of such a part, first waits for those readers, as for a
    /// SharedLinear storage. Cleared by `touch_shared_done` after a wait that began behind the swap. If the swap never
    /// happens it stays set, since the texture is still the shared one.
    pub(crate) sl_old_readers: bool,
    /// Counting the episodes in which a SharedLinear storage goes from GPU use to CPU writes:
    /// - `sl_gpu_use_gen`: grows with every GPU write mark, and when a settled part is written again.
    /// - `sl_last_write_gpu_gen`: its value when the current episode was counted.
    /// - `sl_kw_waits`: episodes so far; at `sl_keep_on_write` the storage flips to PrivateTwin.
    /// - `sl_wr_all_ok`: all GPU readers in flight were waited for, and no settle, GPU mark, flip or activation came since
    ///   (`queued > 0 && n_cpu > 0`), so the other parts of the same memset need no wait of their own.
    pub(crate) sl_gpu_use_gen: u32,
    pub(crate) sl_last_write_gpu_gen: u32,
    pub(crate) sl_kw_waits: u32,
    pub(crate) sl_wr_all_ok: bool,
    /// The CPU has read a `Gpu` part of this SharedLinear storage. From then on CPU writes never flip it to PrivateTwin,
    /// which would cost a readback every frame.
    pub(crate) sl_cpu_reads_gpu: bool,
    /// Episodes in which a CPU write beside this SharedLinear storage's bytes had to wait for it. Counted like
    /// `sl_kw_waits`; at `sl_keep_on_write` the storage flips to PrivateTwin unless `sl_cpu_reads_gpu`, so such stores
    /// don't wait forever.
    pub(crate) sl_last_nbr_wait_gpu_gen: u32,
    pub(crate) sl_nbr_waits: u32,
    /// `Coherence::gpu_idle_clock` at this storage's last GPU use (add, announce, activate, revive, GPU write mark, raw
    /// GPU write, overlap in `current_begin`, `sync_one_mips`).
    pub(super) gpu_use_clock: u64,
    /// Retired: `sync_begin_with_filter` leaves its queued `Cpu` slots alone. Listed in `Coherence::cpu_taken_stors`,
    /// checked again at every sync, revived by `note_gpu_use` or when the gate no longer holds.
    pub(super) cpu_taken: bool,
    /// Revived, but the `Cpu` slots from its retirement are not settled yet: a raw GPU write still drops snapshots it
    /// overlaps (`cpu_taken_raw_unsnap`). Cleared when `sync_one_mips` (all mips) or a sync settles it.
    pub(super) cpu_taken_unsettled: bool,
    pub(super) slots: Vec<CohSlot>,
}

#[derive(Copy, Clone, Debug)]
pub(super) struct IdEntry {
    pub(super) stor: Option<StorId>,
    pub(super) handle: u32,
    pub(super) stencil: u32,
}

impl Default for IdEntry {
    fn default() -> Self {
        Self { stor: None, handle: 0, stencil: 0 }
    }
}

pub struct Coherence {
    pub(super) stors: Vec<Option<Stor>>, // index 0 is reserved NULL
    pub(super) free_stors: Vec<u32>,
    pub(super) ids: Vec<IdEntry>,        // index 0 is reserved NULL
    pub(super) free_ids: Vec<u32>,
    pub(super) alive: u32,
    pub(super) by_va: FastMap<u64, Vec<(StorId, u32)>>,
    pub(super) by_page: FastMap<u32, Vec<(StorId, u32)>>,
    // A second view can use the same busy part only for the same draw.
    view_exports: FastMap<(StorId, u32, u8), u64>,
    /// By claimed part: the bytes a command wrote by address since (`raw_wrote_page`). The claim does not reach them.
    pub(super) raw_over: FastMap<(StorId, u32, u8), Vec<RawOver>>,
    /// By `Stale` part: CPU stores its texture has not got yet (`owe`). The next sync uploads just these bytes.
    pub(super) owed: FastMap<(StorId, u32, u8), Owed>,
    /// Such a store leaves the part `Stale`. Off (tests only): it waits for the newer GPU bytes, then the part is `Cpu`.
    pub(super) stale_store: bool,
    pub(super) stale_n: [u64; STALE_NSTATS],
    pub(super) demat_cands: FastSet<StorId>,
    pub(super) sweep_tick: u64,
    pub(super) stor_seq: u64,
    pub(crate) covered_bits: Arc<[AtomicU64]>,
    pub(crate) sync_dirty: Arc<AtomicU8>,
    /// Address ranges `(fence_id, lo, hi)` whose mapping exec is about to change (`map_run`). While there are any, no new
    /// `current_begin()` or `touch_begin_page_ex()` (Readback, SharedWait) may take `slot.busy` there. Nearly always
    /// empty.
    pub(super) map_fenced_vas: Vec<(u64, u64, u64)>,
    pub(crate) map_fence_active: Arc<AtomicU32>,
    pub(super) todo: VecDeque<(StorId, u32)>,
    pub(super) merged: Vec<(StorId, u32)>,
    pub(super) dead: Vec<StorId>,
    pub(super) snaps: SnapPool,
    pub(super) handed: u32,
    pub(super) touching: u32,
    pub(super) ended: u64,
    pub(super) next_write_gen: u64,
    pub(super) counts: CohCounts,
    /// The CONV_WIDEN_* counters of `tex_jobs.rs`.
    pub(super) conv_widen: [u64; super::tex_jobs::CONV_WIDEN_NSTATS],
    pub(super) bc_exact_stats: [u64; super::tex_jobs::BCX_NSTATS],
    /// Layouts of recently removed storages, at most `READD_RECENT_CAP`, and `[added again, their bytes, read-only
    /// ones]`: a storage that is removed and soon added again starts all `Stale` and is converted in full.
    pub(super) readd_recent: FastSet<u64>,
    pub(super) readd_fifo: VecDeque<u64>,
    pub(super) conv_readd: [u64; 3],
    /// The `SL_*` counters, and the storages flipped to PrivateTwin whose texture the host has not swapped yet
    /// (`sl_take_detached`, then `sl_detach_done`).
    pub(super) sl_stats: [u64; SL_NSTATS],
    pub(crate) sl_detached: Vec<StorId>,
    /// A SharedLinear storage's `Gpu` part keeps MEM_R, never MEM_W (always on in the game; tests set both). Its texture IS the guest bytes, so every GPU write is in guest memory before the guest's
    /// fence or label that orders a CPU read after it: such a read needs no fault, wait or export. `right_for` still
    /// takes the intersection over all holders of the part. Off: every read of a `Gpu` part faults and waits for the
    /// producers.
    pub(super) sl_direct_read: bool,
    /// The `PT_*` counters.
    pub(super) pt_counts: [u64; PT_NSTATS],
    /// Write-backs of levels and slices that nobody drew (XNATIVE_MEMGATE=1): see `UNDRAWN_*`.
    pub(super) count_undrawn: bool,
    pub(super) undrawn: Undrawn,
    /// Flipped storages whose `Gpu` parts must lose the MEM_R of direct reads: the host takes the marks
    /// (`sl_take_revokes`) before the call that flipped them returns to the guest.
    pub(super) sl_revoke: Vec<StorId>,
    /// 0: a CPU store into a GPU-visible SharedLinear storage's own bytes flips it to PrivateTwin at once. N: it waits
    /// for the readers and stays SharedLinear until its Nth episode of CPU writes (`SL_KEEP_ON_WRITE_DEFAULT`).
    pub(super) sl_keep_on_write: u32,
    /// For one touch: another owner has a texture on this part, which counts as data (tex.h: texSetOutside).
    pub(super) outside_data: bool,
    /// Clock for "not used by the GPU for a while". It ticks with every demat sweep and every `IDLE_CLOCK_SYNCS` syncs:
    /// sweeps alone hardly ever run, only above the memory threshold.
    pub(super) gpu_idle_clock: u64,
    pub(super) idle_clock_syncs: u32,
    /// Retired storages, looked at again at the start of every `sync_begin_with_filter`.
    pub(super) cpu_taken_stors: Vec<StorId>,
    /// Faults that the tests plant (coh_land_tests.rs), one per bit:
    /// 0 a SharedLinear remap keeps the old binding; 1 `touch_shared_done` publishes a Gpu part whose write generation moved;
    /// 2 a store in a sibling part waits for readers only if it overlaps the storage; 3 a store into its own bytes stays by hand;
    /// 4 a read skips the export of a PrivateTwin it overlaps; 5 a store flips the storage before the readers were waited for;
    /// 6 the old readers of a flipped storage are not waited for; 7 a SharedLinear `Gpu` part grants R whatever else is in the part;
    /// 8 a flip leaves MEM_R on `Gpu` parts; 9 a SharedLinear `Gpu` or `Both` part grants W too; 10 a GPU mark on a `Cpu` part is
    /// dropped; 11 no export before a remap; 12 the pending CPU merge of a `Gpu` part waits for the next fault, not the next sync;
    /// 13 a kept store is granted without waiting for readers; 15 `sl_wr_all_ok` survives `settle_slot`; 16 no wait while
    /// `sl_gpu_use_gen == 0`, even with a GPU reader in flight; 17 a store by hand leaves the holders it overlaps unchanged.
    #[cfg(test)]
    pub(super) neg_sl: u32,
}

/// How many removed layouts `readd_recent` remembers.
pub const READD_RECENT_CAP: usize = 65536;

/// The reuse key also distinguishes formats and plane and metadata ranges.
fn readd_key(l: &CohLayout) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for v in [
        l.va, l.bytes, l.mode as u64, l.planes as u64 | (l.nmeta as u64) << 8 | (l.family as u64) << 16
            | (l.plane0_e as u64) << 24 | (l.plane0_block as u64) << 32,
        l.plane_at[0], l.plane_at[1], l.plane_bytes[0], l.plane_bytes[1], l.meta_at[0], l.meta_at[1],
        l.meta_bytes[0], l.meta_bytes[1], l.dim as u64 | (l.format as u64) << 32,
        l.width as u64 | (l.height as u64) << 32, l.depth as u64 | (l.levels as u64) << 32, l.slices as u64,
    ] {
        h = (h ^ v).wrapping_mul(0x0000_0100_0000_01b3);
        h ^= h >> 29;
    }
    h
}

/// Stores into a 16 KiB part done by hand before the part is granted instead.
pub const BY_HAND_CAP: u8 = 8;
/// The same for a part with bytes of a SharedLinear storage whose readers would have to be waited for: a store by hand
/// costs a fault of microseconds, the wait a GPU drain. After 255 such stores in one Both period the part is granted,
/// with the wait.
pub const BY_HAND_CAP_SL: u8 = u8::MAX;

/// Bit 31 of a texture id of `sync_one_mips` (`GFX_SYNC_TEX_WRITABLE` in gfx_cmdlist.c): a recorded command reads or writes this
/// writable texture outside any SRV or UAV row. The sync notes the GPU use, which revives a retired storage, and settles its `Cpu`
/// slots for every mip. `revive_prepare` ignores a tagged id.
///
/// Retiring a storage loses nothing only if every later GPU use reaches this code before the GPU touches the texture:
/// - SRV and UAV rows and RTV and DSV pins are checked at every submit's sync (`cpu_taken_recheck`).
/// - Copies, blits, target binds and clears name the texture with this bit before the submit.
/// - Raw GPU writes over a retired part drop its snapshot (`cpu_taken_raw_unsnap`); GPU write marks revive.
/// - `PresentX` and the frame dump sync their planes the same way (`present_sync_planes` in xnative_d3d12_bridge.inc).
/// A new host path that reads a writable texture without a command list must sync it like this first.
pub const SYNC_ONE_WRITABLE_USE: u32 = 1 << 31;
const _: () = assert!(MAX_IDS < SYNC_ONE_WRITABLE_USE as usize, "a tex id must never carry SYNC_ONE_WRITABLE_USE");
/// A storage is idle once `gpu_idle_clock >= gpu_use_clock + CPU_TAKEN_IDLE_SWEEPS`.
pub const CPU_TAKEN_IDLE_SWEEPS: u64 = 2;
/// `gpu_idle_clock` also ticks once per this many `sync_begin_with_filter` calls (one per submit with sync work), so
/// without demat sweeps a storage is idle 64 to 128 syncs after its last GPU use.
pub const IDLE_CLOCK_SYNCS: u32 = 64;

impl Coherence {
    pub fn new() -> Self {
        let covered_bits: Arc<[AtomicU64]> =
            (0..COVERED_WORDS).map(|_| AtomicU64::new(0)).collect::<Vec<_>>().into();
        Self {
            stors: vec![None], free_stors: Vec::new(),
            ids: vec![IdEntry::default()], free_ids: Vec::new(), alive: 0,
            by_va: FastMap::default(), by_page: FastMap::default(), raw_over: FastMap::default(),
            view_exports: FastMap::default(),
            owed: FastMap::default(), stale_store: true, stale_n: [0; STALE_NSTATS],
            demat_cands: FastSet::default(),
            sweep_tick: 0, stor_seq: 0,
            covered_bits, sync_dirty: Arc::new(AtomicU8::new(0)),
            map_fenced_vas: Vec::new(), map_fence_active: Arc::new(AtomicU32::new(0)),
            todo: VecDeque::new(), merged: Vec::new(), dead: Vec::new(),
            snaps: SnapPool::new(),
            handed: 0, touching: 0, ended: 0, next_write_gen: 0,
            counts: CohCounts::default(),
            conv_widen: [0; super::tex_jobs::CONV_WIDEN_NSTATS],
            bc_exact_stats: [0; super::tex_jobs::BCX_NSTATS],
            readd_recent: FastSet::default(), readd_fifo: VecDeque::new(), conv_readd: [0; 3],
            sl_stats: [0; SL_NSTATS], sl_detached: Vec::new(), sl_direct_read: true, sl_revoke: Vec::new(),
            pt_counts: [0; PT_NSTATS], count_undrawn: false, undrawn: Undrawn::default(), sl_keep_on_write: SL_KEEP_ON_WRITE_DEFAULT,
            outside_data: false,
            gpu_idle_clock: 0, idle_clock_syncs: 0, cpu_taken_stors: Vec::new(),
            #[cfg(test)]
            neg_sl: 0,
        }
    }

    #[inline]
    fn set_page_covered(&self, pg: u32, on: bool) {
        if (pg as usize) < COVERED_PAGES {
            let w = &self.covered_bits[(pg as usize) >> 6];
            let bit = 1u64 << (pg & 63);
            if on { w.fetch_or(bit, Ordering::Release); } else { w.fetch_and(!bit, Ordering::Release); }
        }
    }

    #[inline] pub fn set_outside_data(&mut self, on: bool) { self.outside_data = on; }
    /// Whether any storage is retired; the C interface then passes its filter for rowless storages to `sync_begin`.
    #[inline] pub fn has_cpu_taken(&self) -> bool { !self.cpu_taken_stors.is_empty() }
    #[inline] pub fn gpu_idle_clock(&self) -> u64 { self.gpu_idle_clock }
    /// Advances the GPU-idle clock.
    #[inline] pub fn tick_gpu_idle_clock(&mut self) { self.gpu_idle_clock = self.gpu_idle_clock.wrapping_add(1); }
    #[inline] pub fn stor_has_mapped_cpu(&self, tex_id: u32) -> bool {
        self.stor_of_tex(tex_id)
            .and_then(|sid| self.stor(sid))
            .is_some_and(|st| !st.removed && st.mapped_slots > 0 && st.mapped_cpu > 0)
    }
    #[inline] pub fn handed_seq(&self) -> u32 { self.handed }
    #[inline] pub fn ended_ticket(&self) -> u64 { self.ended }
    #[inline] pub fn has_todo(&self) -> bool { !self.todo.is_empty() }

    #[inline]
    fn is_va_map_fenced(&self, slot_va: u64) -> bool {
        !self.map_fenced_vas.is_empty()
            && self.map_fenced_vas.iter().any(|&(_, lo, hi)| slot_va >= lo && slot_va < hi)
    }

    #[inline]
    pub fn has_va_slots(&self, va: u64, npages: u32) -> bool {
        !self.by_va.is_empty()
            && (0..npages).any(|i| self.by_va.contains_key(&va.wrapping_add((i as u64) * MEM_PAGE)))
    }

    #[inline] pub fn stor(&self, sid: StorId) -> Option<&Stor> { self.stors.get(sid.0 as usize).and_then(|o| o.as_ref()) }
    #[inline] pub(crate) fn stor_mut(&mut self, sid: StorId) -> Option<&mut Stor> { self.stors.get_mut(sid.0 as usize).and_then(|o| o.as_mut()) }
    #[inline] pub fn stor_of_tex(&self, id: u32) -> Option<StorId> { self.ids.get(id as usize).and_then(|e| e.stor) }
    #[inline] pub fn stor_handles(&self, sid: StorId) -> Option<(u32, u32)> { self.stor(sid).map(|s| (s.handle, s.stencil)) }
    #[inline] pub fn stor_va(&self, sid: StorId) -> u64 { self.stor(sid).map(|s| s.layout.va).unwrap_or(0) }
    #[inline] pub fn stor_tex_ids(&self, sid: StorId) -> Option<&[u32]> { self.stor(sid).map(|s| s.tex_ids.as_slice()) }

    fn alloc_stor_id(&mut self) -> StorId {
        if let Some(i) = self.free_stors.pop() {
            StorId(i)
        } else {
            let i = self.stors.len() as u32;
            self.stors.push(None);
            StorId(i)
        }
    }

    fn alloc_tex_id(&mut self) -> Option<u32> {
        if self.alive >= MAX_ALIVE { return None; }
        if let Some(id) = self.free_ids.pop() { return Some(id); }
        let id = self.ids.len();
        if id > MAX_IDS { return None; }
        self.ids.push(IdEntry::default());
        Some(id as u32)
    }

    fn bump_announced(&mut self, sid: StorId) {
        self.stor_seq = self.stor_seq.wrapping_add(1).max(1);
        let aseq = self.stor_seq;
        if let Some(st) = self.stor_mut(sid) {
            st.idle_since_sweep = 0;
            st.announced_seq = aseq;
        }
        // Add, join and revive announce that the GPU will use the storage.
        self.note_gpu_use(sid);
    }

    fn clear_slot_snaps(&mut self, sid: StorId, si: usize, part: usize, drop_snap: bool) {
        let (mut sn, mut mg) = self.stor_mut(sid).map(|st| {
            let sl = &mut st.slots[si];
            let s = if drop_snap { std::mem::replace(&mut sl.snap[part], 0) } else { 0 };
            sl.merge_coal &= !(1u8 << part);
            (s, std::mem::replace(&mut sl.merge[part], 0))
        }).unwrap_or((0, 0));
        self.snaps.drop_slot(&mut sn);
        self.snaps.drop_slot(&mut mg);
    }

    /// `clear_jobs_and_mark`: from `settle_slot`, for a CPU-store snapshot, whose merge may be joined (`merge_coal`).
    /// False: from `current_begin`, whose merge feeds a readback and stays exact.
    fn promote_snap_to_merge(&mut self, sid: StorId, si: u32, part: usize, clear_jobs_and_mark: bool) {
        let mut old_m = {
            let sl = &mut self.stors[sid.0 as usize].as_mut().unwrap().slots[si as usize];
            let om = sl.merge[part];
            sl.merge[part] = sl.snap[part];
            sl.snap[part] = 0;
            if clear_jobs_and_mark { sl.merge_coal |= 1u8 << part; } else { sl.merge_coal &= !(1u8 << part); }
            if clear_jobs_and_mark {
                sl.jobs[part] = 0;
                sl.marking |= 1u8 << part;
                sl.h.bump();
            }
            om
        };
        self.snaps.drop_slot(&mut old_m);
        self.merged.push((sid, si));
        self.sync_dirty.store(1, Ordering::SeqCst);
    }

    pub(super) fn set_part_state(&mut self, sid: StorId, si: usize, part: usize, to: PartState) {
        self.set_part_state_why(sid, si, part, to, 0);
    }

    #[inline]
    fn adj_state_count(counts: &mut CohCounts, st: &mut Stor, mapped: bool, s: PartState, add: bool) {
        let step = |v: &mut u32| *v = if add { *v + 1 } else { v.saturating_sub(1) };
        let step64 = |v: &mut u64| *v = if add { *v + 1 } else { v.saturating_sub(1) };
        match s {
            PartState::Both => { step64(&mut counts.parts_both); step(&mut st.n_both); }
            PartState::Cpu => {
                step64(&mut counts.parts_cpu);
                step(&mut st.n_cpu);
                if mapped { step(&mut st.mapped_cpu); }
            }
            PartState::Gpu => { step64(&mut counts.parts_gpu); step(&mut st.n_gpu); }
            PartState::Stale => step(&mut st.n_stale),
            _ => {}
        }
    }

    pub(super) fn set_part_state_why(&mut self, sid: StorId, si: usize, part: usize, to: PartState, why: u8) {
        if to != PartState::Gpu { self.raw_drop(sid, si, part, u64::MAX); }
        if to != PartState::Stale { self.owed_drop(sid, si, part, to == PartState::Gpu); }
        let Some(st) = self.stors[sid.0 as usize].as_mut() else { return };
        let was_demat = Self::classify_demat_kind(st).is_some();
        let mapped = st.slots[si].page.is_some();
        let from = st.slots[si].state[part];
        Self::adj_state_count(&mut self.counts, st, mapped, from, false);
        Self::adj_state_count(&mut self.counts, st, mapped, to, true);
        if st.n_gpu == 0 {
            st.rb_poison = false;
        }
        if st.removed && from == PartState::Gpu { st.left = st.left.saturating_sub(1); }
        if to != PartState::Cpu { self.snaps.drop_slot(&mut st.slots[si].snap[part]); }
        if matches!(to, PartState::Stale | PartState::None) { self.snaps.drop_slot(&mut st.slots[si].merge[part]); }
        // A part that leaves Cpu or Both has no CPU merge to join any more.
        if matches!(to, PartState::Gpu | PartState::Stale | PartState::None) { st.slots[si].merge_coal &= !(1u8 << part); }
        let sl = &mut st.slots[si];
        if to == PartState::Both { sl.by_hand_hits[part] = 0; }
        if to != PartState::Gpu { sl.gmerge &= !(1u8 << part); }
        sl.spared &= !(1u8 << part);
        sl.begun &= !(1u8 << part);
        sl.aged &= !(1u8 << part);
        sl.state[part] = to;
        sl.h.record(part, from, to, why);
        let now_demat = Self::classify_demat_kind(st).is_some();
        if was_demat != now_demat {
            if now_demat {
                self.demat_cands.insert(sid);
            } else {
                st.idle_since_sweep = 0;
                self.demat_cands.remove(&sid);
            }
        }
    }

    #[inline]
    fn update_sync_dirty(&self) {
        // A retired storage keeps this set: `texSync` skips `sync_begin` when it is 0, and every submit must look at the
        // storage again (`cpu_taken_recheck`) before its GPU work.
        let dirty = u8::from(!self.todo.is_empty() || !self.merged.is_empty() || !self.dead.is_empty()
            || !self.cpu_taken_stors.is_empty());
        self.sync_dirty.store(dirty, Ordering::SeqCst);
    }

    fn push_todo(&mut self, sid: StorId, si: u32) {
        let Some(st) = self.stors[sid.0 as usize].as_mut() else { return };
        if st.slots[si as usize].todo { return; }
        st.slots[si as usize].todo = true;
        st.queued += 1;
        self.todo.push_back((sid, si));
        self.sync_dirty.store(1, Ordering::SeqCst);
    }

    fn by_page_insert(&mut self, pg: u32, sid: StorId, si: u32) {
        let (prev_len, first_other) = {
            let v = self.by_page.entry(pg).or_default();
            let pl = v.len();
            let fo = (pl == 1).then(|| v[0].0);
            v.push((sid, si));
            (pl, fo)
        };
        if prev_len == 0 {
            self.set_page_covered(pg, true);
        } else {
            if let Some(osid) = first_other { if let Some(ost) = self.stor_mut(osid) { ost.shared_page_slots += 1; } }
            if let Some(st) = self.stor_mut(sid) { st.shared_page_slots += 1; }
        }
    }

    fn by_page_remove(&mut self, pg: u32, sid: StorId, si: u32) {
        let (was_shared, sole_remaining) = match self.by_page.get_mut(&pg) {
            Some(v) => {
                let prev_len = v.len();
                v.retain(|&(s, i)| !(s == sid && i == si));
                if v.len() == prev_len { return; }
                if v.is_empty() {
                    self.by_page.remove(&pg);
                    self.set_page_covered(pg, false);
                    (false, None)
                } else {
                    (prev_len >= 2, (prev_len >= 2 && v.len() == 1).then(|| v[0].0))
                }
            }
            None => return,
        };
        if was_shared { if let Some(st) = self.stor_mut(sid) { st.shared_page_slots = st.shared_page_slots.saturating_sub(1); } }
        if let Some(osid) = sole_remaining {
            if let Some(ost) = self.stor_mut(osid) { ost.shared_page_slots = ost.shared_page_slots.saturating_sub(1); }
        }
    }

    fn page_in(&mut self, sid: StorId, si: u32, page: Option<u32>) {
        if let Some(st) = self.stors[sid.0 as usize].as_mut() {
            st.slots[si as usize].page = page;
            st.slots[si as usize].h.bump();
        }
        if let Some(pg) = page { self.by_page_insert(pg, sid, si); }
    }

    fn page_out(&mut self, sid: StorId, si: u32) {
        let old = self.stor_mut(sid).and_then(|st| {
            st.slots[si as usize].page.take()
        });
        if let Some(pg) = old { self.by_page_remove(pg, sid, si); }
    }

    /// The CPU access that `part` of physical `page` may have: the intersection over every holder of the 16 KiB part.
    /// `Gpu` allows nothing, because the newest bytes are in a twin or still being written; a SharedLinear storage with
    /// `sl_direct_read` keeps MEM_R, but not MEM_W, since a CPU store must wait for the GPU's readers. `Both` and a live
    /// `Stale` allow reads. `Meta` allows nothing unless a `Cpu` holder owns the part.
    pub fn right_for(&self, page: u32, part: usize) -> u8 {
        let Some(holders) = self.by_page.get(&page) else { return MEM_RW };
        let mut r = MEM_RW;
        // Planted fault: a SharedLinear `Gpu` part grants R whatever else is in the part.
        #[cfg(test)]
        let leak_r = self.neg_sl & 128 != 0;
        #[cfg(not(test))]
        let leak_r = false;
        // Planted fault: a SharedLinear `Gpu` or `Both` part also grants W.
        #[cfg(test)]
        let leak_w = self.neg_sl & 512 != 0;
        #[cfg(not(test))]
        let leak_w = false;
        let mut leaked = 0u8;
        let mut sl_dr = false;   // a direct-read SharedLinear `Gpu` holder set r = R
        for &(sid, si) in holders {
            let Some(st) = self.stor(sid) else { continue };
            let s = st.slots[si as usize].state[part];
            // Even a retired surface may still be writing this page.
            if st.slots[si as usize].busy & (1 << part) != 0 && self.view_exports.contains_key(&(sid, si, part as u8)) { return 0; }
            // The texture of a removed SharedLinear storage is guest memory until its last user has ended.
            let sl_direct = self.sl_direct_read && st.rep == Representation::SharedLinear;
            match s {
                PartState::Gpu if sl_direct && leak_w => leaked |= MEM_RW,
                PartState::Gpu if sl_direct => { r &= MEM_R; sl_dr = true; if leak_r { leaked |= MEM_R; } }
                PartState::Gpu => r = 0,
                PartState::Both if sl_direct && leak_w => leaked |= MEM_RW,
                PartState::Both => r &= MEM_R,
                PartState::Stale if !st.removed => r &= MEM_R,
                _ => {}
            }
        }
        if r == MEM_RW && leaked == 0 {
            for &(sid, si) in holders {
                let Some(st) = self.stor(sid) else { continue };
                match st.slots[si as usize].state[part] {
                    PartState::Cpu => return r,
                    PartState::Meta => r = 0,
                    _ => {}
                }
            }
        } else if r != 0 && sl_dr {
            // A SharedLinear `Gpu` part never grants R over a `Meta` holder.
            if holders.iter().any(|&(sid, si)| self.stor(sid).is_some_and(|st| st.slots[si as usize].state[part] == PartState::Meta)) {
                r = 0;
            }
        }
        r | leaked
    }

    pub(super) fn want_mark(&self, page: Option<u32>, part: usize, marks: &mut Vec<CohMark>) {
        if let Some(pg) = page {
            marks.push(CohMark { page: pg, part: part as u8, right: self.right_for(pg, part) });
        }
    }

    /// Makes all other live or removed `Gpu` holders on `(pg, part)` `Stale`, or `None` if removed. `skip_live_ro`: leave
    /// live read-only twins alone (a read-only twin is being activated).
    fn shadow_overlaps(&mut self, sid: StorId, si: usize, part: usize, pg: u32, skip_live_ro: bool) -> bool {
        let Some((lo, hi)) = self.stor(sid).map(|st| st.slots[si].span_in_page(st.layout.va, part)) else {
            return false;
        };
        let Some(holders) = self.by_page.get(&pg).filter(|h| h.len() > 1).map(|v| SmallHolders::from_slice(v)) else {
            return false;
        };
        let mut hit = false;
        for &(osid, osi) in holders.as_slice() {
            if osid == sid { continue; }
            let Some((orem, aged)) = self.stor(osid).and_then(|ost| {
                let oslot = &ost.slots[osi as usize];
                let ost_p = oslot.state[part];
                if oslot.holds[part] == PartState::None
                    || (ost.removed && ost_p != PartState::Gpu)
                    || (skip_live_ro && !ost.removed && !ost.writable)
                    || matches!(ost_p, PartState::Stale | PartState::Meta | PartState::None)
                {
                    return None;
                }
                let (l, h) = oslot.span_in_page(ost.layout.va, part);
                let aged = matches!(ost_p, PartState::Both | PartState::Gpu) && oslot.merge[part] == 0 && oslot.rawm & (1u8 << part) == 0;
                (l < hi && lo < h).then_some((ost.removed, aged))
            }) else {
                continue;
            };
            self.set_part_state(osid, osi as usize, part, if orem { PartState::None } else { PartState::Stale });
            if aged && !orem {
                if let Some(ost) = self.stor_mut(osid) { ost.slots[osi as usize].aged |= 1u8 << part; }
            }
            hit = true;
        }
        hit
    }

    /// Whether a live texture on the same bytes has the newest pixels and its last writer came after `epoch`.
    fn hunt_newer(&self, sid: StorId, si: usize, part: usize, pg: u32, epoch: u64) -> bool {
        let Some(st) = self.stor(sid) else { return false };
        let Some(holders) = self.by_page.get(&pg) else { return false };
        let (lo, hi) = st.slots[si].span_in_page(st.layout.va, part);
        holders.iter().any(|&(osid, osi)| osid != sid && self.stor(osid).is_some_and(|ost| {
            let slot = &ost.slots[osi as usize];
            let (l, h) = slot.span_in_page(ost.layout.va, part);
            !ost.removed && slot.state[part] == PartState::Gpu && !ost.rb_poison && ost.rb_epoch > epoch && l < hi && lo < h
        }))
    }

    pub(super) fn newer_alias(&self, sid: StorId, si: usize, part: usize) -> bool {
        let Some(st) = self.stor(sid) else { return false };
        let Some(pg) = st.slots[si].page else { return false };
        let Some(holders) = self.by_page.get(&pg).filter(|h| h.len() > 1) else { return false };
        let (lo, hi) = st.slots[si].span_in_page(st.layout.va, part);
        holders.iter().any(|&(osid, osi)| {
            if osid == sid { return false; }
            let Some(ost) = self.stor(osid).filter(|o| !o.removed) else { return false };
            let oslot = &ost.slots[osi as usize];
            let st_p = oslot.state[part];
            if oslot.holds[part] == PartState::None
                || !(st_p == PartState::Gpu
                    || (st_p == PartState::Cpu && oslot.snap[part] != 0)
                    || (st_p == PartState::Both && ost.writable))
            {
                return false;
            }
            let (l, h) = oslot.span_in_page(ost.layout.va, part);
            l < hi && lo < h
        })
    }

    /// Moves the mapped `Cpu` parts of `(sid, si)` to `Both`; their snapshots become merges for diff uploads.
    fn settle_slot(
        &mut self,
        sid: StorId,
        si: u32,
        when: SettleWhen,
        stamp: u32,
        changes: &mut Vec<CohChange>,
        marks: &mut Vec<CohMark>,
    ) {
        let (page, handle, stencil, span_lo, span_hi) = match self.stor(sid) {
            Some(st) if (si as usize) < st.slots.len() => {
                let sl = &st.slots[si as usize];
                (sl.page, st.handle, st.stencil, sl.span_lo, sl.span_hi)
            }
            _ => return,
        };
        let Some(pg) = page else { return };
        // The bytes of a SharedLinear storage's Cpu parts are in the texture already: Both, no job, protected again. A
        // flipped storage settles like any twin even before the host's swap: a job names the exec handle, and exec
        // resolves it after it has flushed the swap's copy (`flush_pending_tex_upgrades`), so an upload lands in the
        // current texture and is not overwritten.
        let is_sl = self.stor(sid).is_some_and(|st| st.rep == Representation::SharedLinear);
        if is_sl {
            let mut settled_any = false;
            for p in 0..4usize {
                let st_p = self.stor(sid).map(|st| st.slots[si as usize].state[p]).unwrap_or(PartState::None);
                if st_p != PartState::Cpu { continue; }
                if let Some(st) = self.stor_mut(sid) {
                    let sl = &mut st.slots[si as usize];
                    let pbit = 1u8 << p;
                    // Only parts that faulted on a CPU write themselves: siblings granted along with them must not look
                    // like a new episode when a sync runs in the middle of a memset.
                    if (sl.sl_faulted_mask & pbit) != 0 {
                        sl.sl_settled_mask |= pbit;
                        sl.sl_faulted_mask &= !pbit;
                    }
                    sl.sl_wr_ok &= !pbit;
                    sl.jobs[p] = 0;
                    sl.h.bump();
                }
                settled_any = true;
                self.sl_stats[SL_UPLOADS_SKIPPED] += 1;
                self.set_part_state_why(sid, si as usize, p, PartState::Both, 2);
                self.want_mark(Some(pg), p, marks);
            }
            if settled_any {
                // Planted fault: `sl_wr_all_ok` survives a sync, so the CPU may write another part under a new GPU
                // reader.
                #[cfg(test)]
                let keep_stale = self.neg_sl & 32768 != 0;
                #[cfg(not(test))]
                let keep_stale = false;
                if !keep_stale {
                    if let Some(st) = self.stor_mut(sid) { st.sl_wr_all_ok = false; }
                }
            }
            return;
        }
        let mut c = CohChange {
            stor_id: sid, slot_idx: si, page: pg, handle, stencil,
            parts: 0, merges: 0, span_lo, span_hi,
        };
        // Merges whose bytes came from the GPU side (the pending CPU merge of a `Gpu` part).
        let mut gpu_merges = 0u8;
        for p in 0..4usize {
            let (st_p, copied, gm) = match self.stor(sid) {
                Some(st) => { let sl = &st.slots[si as usize]; (sl.state[p], sl.snap[p] != 0, sl.gmerge & (1u8 << p) != 0) }
                None => return,
            };
            // Planted fault: leave the pending merge to the next fault, after later GPU work.
            #[cfg(test)]
            let gm = gm && self.neg_sl & 4096 == 0;
            if st_p == PartState::Gpu && gm && when == SettleWhen::Sync {
                // A `Gpu` part with a pending CPU merge: the CPU's stores go into the twin NOW, before later GPU work
                // reads or writes it. The part stays `Gpu` and needs no mark, it is protected already. `handed_done`
                // drops the snapshot.
                if let Some(st) = self.stor_mut(sid) { st.slots[si as usize].gmerge &= !(1u8 << p); }
                self.merged.push((sid, si));
                c.merges |= 1u8 << p;
                gpu_merges |= 1u8 << p;
                let _ = self.raw_give(sid, si, p);
                self.pt_counts[PT_CPU_MARK_SYNCED] += 1;
                continue;
            }
            if st_p == PartState::Gpu && when == SettleWhen::Sync && self.raw_give(sid, si, p) {
                // Bytes written by address over a claimed part: into the texture before the next work can see it. The claim
                // stays on the rest; the ranges go when the jobs were handed out.
                self.merged.push((sid, si));
                c.merges |= 1u8 << p;
                gpu_merges |= 1u8 << p;
                continue;
            }
            if st_p == PartState::Stale && when == SettleWhen::Sync && self.owed_new(sid, si, p) {
                if self.gpu_claims(sid, si, p) {
                    // CPU stores beside bytes the GPU still has: only the stored bytes go into this texture, the part
                    // stays `Stale`. The mark waits for a store by hand that is still under way; a later one faults again.
                    self.owed_give(sid, si, p);
                    c.merges |= 1u8 << p;
                    self.want_mark(Some(pg), p, marks);
                    continue;
                }
                // Guest memory has everything by now: the whole part, as after any store.
                self.stale_n[STALE_WHOLE] += 1;
                self.set_part_state_why(sid, si as usize, p, PartState::Cpu, 7);
            } else if st_p != PartState::Cpu { continue; }
            if copied {
                self.promote_snap_to_merge(sid, si, p, true);
                c.merges |= 1u8 << p;
            } else {
                c.parts |= 1u8 << p;
                if let Some(st) = self.stor_mut(sid) {
                    let sl = &mut st.slots[si as usize];
                    sl.jobs[p] = stamp;
                    sl.h.bump();
                }
            }
            let why = match when {
                SettleWhen::Sync if copied => 3,
                SettleWhen::Sync if stamp == 0 => 4,
                SettleWhen::Sync => 2,
                SettleWhen::Map => 11,
            };
            self.set_part_state_why(sid, si as usize, p, PartState::Both, why);
            self.want_mark(Some(pg), p, marks);
        }
        if (c.parts | c.merges) != 0 {
            if let Some(st) = self.stor_mut(sid) {
                // CPU stores alone are no GPU use: they must not make a dead texture look busy to every sweep. Uploads
                // of whole parts and GPU-side merges do reset the idle time.
                if c.parts != 0 || gpu_merges != 0 { st.idle_since_sweep = 0; }
            }
            self.clear_gpu_lost_if_clean(sid, false);
            changes.push(c);
        }
    }

    /// Settles merged parts again that a late CPU write fault took back while `memMark` was on its way.
    pub fn confirm_marks(
        &mut self,
        changes: &mut Vec<CohChange>,
        from: usize,
        when: SettleWhen,
        stamp: u32,
        marks_out: &mut Vec<CohMark>,
    ) {
        for i in from..changes.len() {
            let (sid, si, merges) = (changes[i].stor_id, changes[i].slot_idx, changes[i].merges);
            if merges == 0 { continue; }
            // The merge of a `Gpu` part never had a marking bit, so it was not taken back.
            let back = self.stor_mut(sid)
                .and_then(|st| st.slots.get_mut(si as usize))
                .map(|sl| {
                    // Nor had a `Stale` part's (`owed`).
                    let gpu = (0..4usize).fold(0u8, |m, p| m | (u8::from(matches!(sl.state[p], PartState::Gpu | PartState::Stale)) << p));
                    let b = merges & !sl.marking & !gpu;
                    sl.marking &= !merges;
                    b
                })
                .unwrap_or(0);
            changes[i].merges ^= back;
            if back != 0 { self.settle_slot(sid, si, when, stamp, changes, marks_out); }
        }
    }

    /// Test view of one slot part: (state, by_hand_hits).
    #[cfg(test)]
    pub fn test_slot_part(&self, sid: StorId, si: u32, part: usize) -> Option<(PartState, u8)> {
        self.stor(sid).and_then(|st| st.slots.get(si as usize)).map(|sl| (sl.state[part], sl.by_hand_hits[part]))
    }

    /// Test view of (sl_gpu_use_gen, sl_last_write_gpu_gen, sl_kw_waits, sl_wr_all_ok).
    #[cfg(test)]
    pub fn test_sl_pingpong(&self, sid: StorId) -> Option<(u32, u32, u32, bool)> {
        self.stor(sid).map(|st| (st.sl_gpu_use_gen, st.sl_last_write_gpu_gen, st.sl_kw_waits, st.sl_wr_all_ok))
    }

    /// Test view of `sl_cpu_reads_gpu`.
    #[cfg(test)]
    pub fn test_sl_cpu_reads_gpu(&self, sid: StorId) -> Option<bool> {
        self.stor(sid).map(|st| st.sl_cpu_reads_gpu)
    }

    /// The GPU uses `sid`: stamps `gpu_use_clock` and revives a retired storage.
    pub(super) fn note_gpu_use(&mut self, sid: StorId) {
        let clk = self.gpu_idle_clock;
        let was = match self.stor_mut(sid) {
            Some(st) => {
                st.gpu_use_clock = clk;
                let was = std::mem::replace(&mut st.cpu_taken, false);
                if was { st.cpu_taken_unsettled = true; }   // until its slots are settled
                was
            }
            None => return,
        };
        if was { self.cpu_taken_requeue(sid); }
    }

    /// Queues every mapped slot of the revived `sid` that holds a `Cpu` part, for the next sync or the one in progress.
    fn cpu_taken_requeue(&mut self, sid: StorId) {
        let nslots = match self.stor(sid) {
            Some(st) if !st.removed => st.slots.len(),
            _ => return,
        };
        self.pt_counts[PT_CPU_TAKEN_REVIVED] += 1;
        for si in 0..nslots {
            let need = self.stor(sid).is_some_and(|st| {
                let sl = &st.slots[si];
                sl.page.is_some() && sl.state.contains(&PartState::Cpu)
            });
            if need { self.push_todo(sid, si as u32); }
        }
    }

    /// A raw GPU write, maybe not landed yet, overlapped `Cpu` parts of `(sid, si)`, which was retired or not settled
    /// since. Their snapshots are older than the raw bytes, and the diff taken at the next sync could miss them. Drop
    /// these snapshots, so the next sync uploads the parts whole. Parts the write misses keep theirs.
    fn cpu_taken_raw_unsnap(&mut self, sid: StorId, si: u32, lo_off: u64, hi_off: u64) {
        for part in 0..4usize {
            let p_lo = (part as u64) * PART_BYTES;
            if lo_off >= p_lo + PART_BYTES || hi_off <= p_lo { continue; }
            let hit = self.stor(sid).is_some_and(|st| {
                let sl = &st.slots[si as usize];
                !st.removed && st.rep == Representation::PrivateTwin && sl.state[part] == PartState::Cpu
                    && sl.snap[part] != 0 && sl.overlaps_in_page(st.layout.va, part, lo_off, hi_off)
            });
            if hit { self.clear_slot_snaps(sid, si as usize, part, true); }
        }
    }

    /// Whether a storage can be retired. All must hold:
    /// - a live writable PrivateTwin with a texture, no swap pending, no old readers, not `gpu_lost`;
    /// - no `Gpu` part: guest memory holds every byte;
    /// - no pins: no add, activation or `current()` on its way;
    /// - not used by the GPU for `CPU_TAKEN_IDLE_SWEEPS` ticks;
    /// - no SRV or UAV row, releasing row or RTV/DSV pin (`is_rowless`): then no dynamic UAV writer can be in flight, and a new view
    ///   needs a row first, which the next sync's `cpu_taken_recheck` sees.
    fn cpu_taken_stor_ok<F>(&self, sid: StorId, is_rowless: &mut F) -> bool
    where
        F: FnMut(&[u32]) -> bool,
    {
        let Some(st) = self.stor(sid) else { return false };
        st.writable && st.rep == Representation::PrivateTwin && !st.removed && !st.sl_detach_pending
            && !st.sl_old_readers && !st.gpu_lost && st.handle != 0 && st.n_gpu == 0 && st.pins == 0
            && self.gpu_idle_clock >= st.gpu_use_clock.saturating_add(CPU_TAKEN_IDLE_SWEEPS)
            && !st.tex_ids.is_empty() && is_rowless(&st.tex_ids)
    }

    /// Whether a slot can be left alone: mapped, no fault, mark or merge on its way, no `Gpu` part, and at least one
    /// `Cpu` part, each with its snapshot from before the store, so that a later revive or GPU write merges exactly what
    /// the CPU changed.
    fn cpu_taken_slot_ok(&self, sid: StorId, si: u32) -> bool {
        if (0..4usize).any(|p| self.owed_new(sid, si, p)) { return false; }
        self.stor(sid).and_then(|st| st.slots.get(si as usize)).is_some_and(|sl| {
            sl.page.is_some()
                && (sl.busy | sl.marking | sl.gmerge | sl.rawm) == 0
                && sl.merge.iter().all(|&m| m == 0)
                && sl.state.contains(&PartState::Cpu)
                && (0..4usize).all(|p| match sl.state[p] {
                    PartState::Gpu => false,
                    PartState::Cpu => sl.snap[p] != 0,
                    _ => true,
                })
        })
    }

    /// At the start of every sync: a retired storage whose gate no longer holds is revived, ahead of this sync's settle
    /// loop. Removed and reused ids are dropped.
    fn cpu_taken_recheck<F>(&mut self, is_rowless: &mut F)
    where
        F: FnMut(&[u32]) -> bool,
    {
        if self.cpu_taken_stors.is_empty() { return; }
        let list = std::mem::take(&mut self.cpu_taken_stors);
        let mut seen: FastSet<StorId> = FastSet::default();
        for sid in list {
            if !seen.insert(sid) || !self.stor(sid).is_some_and(|st| st.cpu_taken) { continue; }
            if self.cpu_taken_stor_ok(sid, is_rowless) {
                self.cpu_taken_stors.push(sid);
            } else {
                if let Some(st) = self.stor_mut(sid) { st.cpu_taken = false; }
                self.cpu_taken_requeue(sid);
            }
        }
    }

    /// Test view of `(cpu_taken, gpu_use_clock, idle_since_sweep)`.
    #[cfg(test)]
    pub fn test_cpu_taken(&self, sid: StorId) -> Option<(bool, u64, u64)> {
        self.stor(sid).map(|st| (st.cpu_taken, st.gpu_use_clock, st.idle_since_sweep))
    }

    /// Test view of `announced_seq`.
    #[cfg(test)]
    pub fn test_stor_view(&self, sid: StorId) -> Option<u64> {
        self.stor(sid).map(|st| st.announced_seq)
    }

    /// Test view: does slot part `(sid, si, part)` hold a CPU-store snapshot?
    #[cfg(test)]
    pub fn test_has_snap(&self, sid: StorId, si: u32, part: usize) -> bool {
        self.stor(sid).and_then(|st| st.slots.get(si as usize)).is_some_and(|sl| sl.snap[part] != 0)
    }

    /// For tests: sets a storage's idle stamp.
    #[cfg(test)]
    pub fn test_set_idle_since_sweep(&mut self, sid: StorId, v: u64) {
        if let Some(st) = self.stor_mut(sid) { st.idle_since_sweep = v; }
    }

    /// Test view of a slot's `merge_coal` bits.
    #[cfg(test)]
    pub fn test_merge_coal(&self, sid: StorId, si: u32) -> Option<u8> {
        self.stor(sid).and_then(|st| st.slots.get(si as usize)).map(|sl| sl.merge_coal)
    }

    pub fn sync_begin(&mut self, changes: &mut Vec<CohChange>, marks: &mut Vec<CohMark>) -> u32 {
        self.sync_begin_with_filter(|_| false, changes, marks)
    }

    /// `sync_begin` with a predicate `is_rowless(&tex_ids)`: a retired writable storage stays retired while it is true.
    pub fn sync_begin_with_filter<F>(
        &mut self,
        mut is_rowless: F,
        changes: &mut Vec<CohChange>,
        marks: &mut Vec<CohMark>,
    ) -> u32
    where
        F: FnMut(&[u32]) -> bool,
    {
        let stamp = self.handed.wrapping_add(1);
        // Retired storages first: the slots of a revived one join `todo` here, so this sync settles them before the GPU
        // work it orders.
        self.idle_clock_syncs += 1;
        if self.idle_clock_syncs >= IDLE_CLOCK_SYNCS {
            self.idle_clock_syncs = 0;
            self.tick_gpu_idle_clock();
        }
        self.cpu_taken_recheck(&mut is_rowless);
        let mut park_cache: FastMap<StorId, bool> = FastMap::default();
        for _ in 0..self.todo.len() {
            let Some((sid, si)) = self.todo.pop_front() else { break };
            if let Some(st) = self.stor_mut(sid) {
                st.slots[si as usize].todo = false;
                st.queued = st.queued.saturating_sub(1);
            }
            // Retired: its CPU stores stay in guest memory (parts `Cpu`, no faults, snapshots or merge jobs) until a GPU
            // use revives it.
            if self.cpu_taken_slot_ok(sid, si) {
                let ok = match park_cache.get(&sid) {
                    Some(&b) => b,
                    None => {
                        let b = self.cpu_taken_stor_ok(sid, &mut is_rowless);
                        park_cache.insert(sid, b);
                        b
                    }
                };
                if ok {
                    let newly = self.stor_mut(sid).is_some_and(|st| !std::mem::replace(&mut st.cpu_taken, true));
                    if newly {
                        self.cpu_taken_stors.push(sid);
                        self.pt_counts[PT_CPU_TAKEN_RETIRED] += 1;
                    }
                    self.pt_counts[PT_CPU_TAKEN_SKIPPED] += 1;
                    continue;
                }
            }
            self.settle_slot(sid, si, SettleWhen::Sync, stamp, changes, marks);
            // The slots of a revived storage were all queued ahead of this loop.
            if let Some(st) = self.stor_mut(sid) { st.cpu_taken_unsettled = false; }
        }
        self.update_sync_dirty();
        stamp
    }

    /// Settles one texture's mapped `Cpu` slots whose pages overlap `mip_mask` (0 or `u32::MAX`: all mips) at once,
    /// outside the handover. A writable use always covers every mip.
    pub fn sync_one_mips(&mut self, tex_id: u32, mip_mask: u32, changes: &mut Vec<CohChange>, marks: &mut Vec<CohMark>) -> u32 {
        if tex_id & SYNC_ONE_WRITABLE_USE != 0 {
            return self.sync_one_mips_inner(tex_id & !SYNC_ONE_WRITABLE_USE, u32::MAX, changes, marks);
        }
        self.sync_one_mips_inner(tex_id, mip_mask, changes, marks)
    }

    fn sync_one_mips_inner(
        &mut self,
        tex_id: u32,
        mip_mask: u32,
        changes: &mut Vec<CohChange>,
        marks: &mut Vec<CohMark>,
    ) -> u32 {
        let Some(sid) = self.stor_of_tex(tex_id) else { return 0 };
        // Such a sync is a GPU use and revives a retired storage before the settle below.
        if self.stor(sid).is_some_and(|st| !st.removed) { self.note_gpu_use(sid); }
        let eff_mask = if mip_mask == 0 { u32::MAX } else { mip_mask };
        let nslots = match self.stor_mut(sid) {
            Some(st) if !st.removed && st.mapped_slots > 0 && st.n_cpu > 0 => st.slots.len(),
            Some(st) => {
                // No mapped `Cpu` slot is left that a raw GPU write could reach.
                if eff_mask == u32::MAX { st.cpu_taken_unsettled = false; }
                return 0;
            }
            None => return 0,
        };
        for si in 0..nslots {
            let needs = match self.stor(sid) {
                Some(st) if st.n_cpu > 0 => {
                    let sl = &st.slots[si];
                    sl.page.is_some()
                        && sl.state.contains(&PartState::Cpu)
                        && super::tex_jobs::slot_overlaps_mip_mask(st, sl.va, eff_mask)
                }
                _ => break,
            };
            if needs { self.settle_slot(sid, si as u32, SettleWhen::Sync, 0, changes, marks); }
        }
        // All mips are settled, so nothing is left from the retirement.
        if eff_mask == u32::MAX {
            if let Some(st) = self.stor_mut(sid) { st.cpu_taken_unsettled = false; }
        }
        0
    }

    pub fn handed_done(&mut self) {
        self.handed = self.handed.wrapping_add(1);
        for (sid, si) in std::mem::take(&mut self.merged) {
            let keep = self.stor(sid).and_then(|st| st.slots.get(si as usize)).map_or(0, |sl| sl.gmerge);
            for p in 0..4usize {
                if keep & (1u8 << p) == 0 { self.clear_slot_snaps(sid, si as usize, p, false); }
                if let Some(v) = self.raw_over.get_mut(&(sid, si, p as u8)) { for r in v.iter_mut() { r.handed |= r.given; } }
            }
        }
        self.update_sync_dirty();
    }

    pub fn ended_check(&mut self, ticket: u64) -> Result<(), ()> {
        if ticket <= self.ended { return Err(()); }
        self.ended = ticket;
        Ok(())
    }

    pub fn take_ready_gone(&mut self) -> Vec<CohGone> {
        let mut out = Vec::new();
        for &sid in &self.dead {
            if let Some(st) = self.stors.get_mut(sid.0 as usize).and_then(|o| o.as_mut()) {
                if st.left == 0 && st.pins == 0 && !st.told {
                    st.told = true;
                    out.push(CohGone { handle: st.handle, stencil: st.stencil, after_ticket: st.after });
                }
            }
        }
        out
    }

    pub fn reap_dead(&mut self) -> Vec<StorId> {
        if !self.dead.iter().any(|&sid| self.stor(sid).is_some_and(|st| st.told && st.pins == 0 && st.queued == 0)) {
            return Vec::new();
        }
        let mut pinned_by_merged: FastSet<StorId> = FastSet::default();
        for &(sid, _) in &self.merged { pinned_by_merged.insert(sid); }
        let mut keep = Vec::with_capacity(self.dead.len());
        let mut gone = Vec::new();
        for sid in std::mem::take(&mut self.dead) {
            if self.stor(sid).is_some_and(|st| st.told && st.pins == 0 && st.queued == 0 && !pinned_by_merged.contains(&sid)) {
                gone.push(sid);
            } else {
                keep.push(sid);
            }
        }
        self.dead = keep;
        self.update_sync_dirty();
        for &sid in &gone {
            self.demat_cands.remove(&sid);
            let nslots = self.stor(sid).map(|s| s.slots.len()).unwrap_or(0);
            for si in 0..nslots {
                let sva = self.stor(sid).unwrap().slots[si].va;
                if let Some(v) = self.by_va.get_mut(&sva) {
                    v.retain(|&(s, i)| !(s == sid && i == si as u32));
                    if v.is_empty() { self.by_va.remove(&sva); }
                }
                self.page_out(sid, si as u32);
                for p in 0..4usize { self.clear_slot_snaps(sid, si, p, true); }
            }
            if !self.raw_over.is_empty() { self.raw_over.retain(|k, _| k.0 != sid); }
            if !self.owed.is_empty() { self.owed.retain(|k, _| k.0 != sid); }
            self.stors[sid.0 as usize] = None;
            self.free_stors.push(sid.0);
        }
        gone
    }

    #[allow(clippy::too_many_arguments)]
    pub fn touch_begin_page_ex(
        &mut self, page: u32, part: usize, is_write: bool, first_iter: bool, by_hand_skip: bool,
        fva: u64, fbytes: u32, allow_by_hand: bool, coalesce: bool,
        part_bytes: Option<&[u8; 16384]>, page_bytes: Option<&[u8; 65536]>,
    ) -> TouchBeginResult {
        let eff_part_bytes = part_bytes.or_else(|| {
            page_bytes.map(|pb| <&[u8; 16384]>::try_from(&pb[part * 16384..(part + 1) * 16384]).unwrap())
        });
        let bit = 1u8 << part;
        let holders = self.by_page.get(&page).map(|v| SmallHolders::from_slice(v)).unwrap_or_else(SmallHolders::empty);

        if !self.view_exports.is_empty() && holders.as_slice().iter().any(|&(sid, si)| self.view_exports.contains_key(&(sid, si, part as u8))) {
            return TouchBeginResult::WaitTurn;
        }

        if first_iter {
            if is_write { self.counts.store_faults += 1; } else { self.counts.load_faults += 1; }
            if by_hand_skip && allow_by_hand && fbytes > 0 && (fbytes as u64) <= MEM_PAGE {
                let (acc_lo, acc_hi) = (fva % MEM_PAGE, (fva % MEM_PAGE) + (fbytes as u64));
                // A write grant is for the WHOLE 16 KiB part, so every holder must allow it. A store that touches no
                // holder's bytes is done by hand, and the part stays protected. That includes one beside a SharedLinear
                // storage whose readers would have to be waited for.
                let sl_part = is_write && self.sl_order_in_part(holders.as_slice(), part);
                let cap = if sl_part { BY_HAND_CAP_SL } else { BY_HAND_CAP };
                let (mut any_overlap, mut any_gpu, mut hit_cap) = (false, false, false);
                // Planted fault: a store into a SharedLinear storage's own bytes stays by hand, without a wait.
                #[cfg(test)]
                let fast_neg = self.neg_sl & 8 != 0;
                #[cfg(not(test))]
                let fast_neg = false;
                for &(sid, si) in holders.as_slice() {
                    let Some(st) = self.stor(sid) else { continue };
                    let sl = &st.slots[si as usize];
                    let st_p = sl.state[part];
                    if matches!(st_p, PartState::None | PartState::Cpu)
                        || (st_p == PartState::Stale && (!is_write || st.removed))
                        || (!is_write && st_p == PartState::Both && (sl.busy & bit) == 0)
                    {
                        continue;
                    }
                    if st_p == PartState::Gpu { any_gpu = true; }
                    else if is_write && sl.by_hand_hits[part] >= cap { hit_cap = true; }
                    if sl.overlaps_in_page(st.layout.va, part, acc_lo, acc_hi)
                        && sl.part_va(part) < st.layout.va.saturating_add(st.layout.bytes)
                        && !(fast_neg && st.rep == Representation::SharedLinear)
                    {
                        any_overlap = true;
                        break;
                    }
                }
                if !any_overlap && (any_gpu || sl_part || !hit_cap) {
                    if is_write && (sl_part || self.sl_gpu_in_part(holders.as_slice(), part)) {
                        self.sl_stats[SL_NBR_WRITE_BYHAND] += 1;
                    }
                    if is_write && !any_gpu && !sl_part {
                        for &(sid, si) in holders.as_slice() {
                            if let Some(st) = self.stor_mut(sid) {
                                let sl = &mut st.slots[si as usize];
                                if sl.state[part] == PartState::Both {
                                    sl.by_hand_hits[part] = sl.by_hand_hits[part].saturating_add(1);
                                }
                            }
                        }
                    }
                    return TouchBeginResult::ByHand;
                }
            }
        }

        let next_handed = self.handed.wrapping_add(1);
        let mut with: Vec<(StorId, u32, u64)> = Vec::new();
        let (mut waits, mut data, mut meta, mut newer) = (false, false, false, false);
        // SharedLinear holders that need only order: a pending writer, and for a write over their bytes the readers in
        // flight too. The last element says whether the item needs the wait for readers.
        let mut sl_items: Vec<(StorId, u32, u64, bool)> = Vec::new();
        let mut sl_readers = false;
        let sl_acc = (is_write && fbytes > 0).then(|| (fva % MEM_PAGE, (fva % MEM_PAGE) + u64::from(fbytes)));
        // Planted fault: wait for readers only if the store overlaps the storage's bytes.
        #[cfg(test)]
        let sl_acc_neg = self.neg_sl & 4 != 0;
        #[cfg(not(test))]
        let sl_acc_neg = false;
        // SharedLinear storages that a CPU store into their own bytes flips to PrivateTwin, before the wait.
        let mut sl_flip: Vec<(StorId, u32)> = Vec::new();
        // SharedLinear storages with a `Both` part beside the written bytes: if this write has to wait for them, it
        // counts as an episode and may flip them (`sl_keep_nbr_write`).
        let mut sl_nbr_flip: Vec<(StorId, u32)> = Vec::new();
        // SharedLinear storages whose Gpu parts the CPU reads in this touch.
        let mut sl_gpu_readers: Vec<StorId> = Vec::new();
        // An access that can be done by hand, with its exact range inside `part`. `rd_meta_overlap`, `wr_meta_overlap`:
        // it overlaps bytes of a `Meta` holder.
        let rd_acc = (!is_write && by_hand_skip && allow_by_hand && fbytes > 0 && u64::from(fbytes) <= PART_BYTES)
            .then(|| (fva % MEM_PAGE, (fva % MEM_PAGE) + u64::from(fbytes)))
            .filter(|&(lo, hi)| lo >= (part as u64) * PART_BYTES && hi <= (part as u64 + 1) * PART_BYTES);
        let wr_acc = (is_write && by_hand_skip && allow_by_hand && fbytes > 0 && u64::from(fbytes) <= PART_BYTES)
            .then(|| (fva % MEM_PAGE, (fva % MEM_PAGE) + u64::from(fbytes)))
            .filter(|&(lo, hi)| lo >= (part as u64) * PART_BYTES && hi <= (part as u64 + 1) * PART_BYTES);
        let (mut rd_meta_overlap, mut wr_meta_overlap) = (false, false);
        // Planted fault: the old readers of a flipped storage are not waited for.
        #[cfg(test)]
        let old_rd_neg = self.neg_sl & 64 != 0;
        #[cfg(not(test))]
        let old_rd_neg = false;
        // Planted fault: a read skips the export of a PrivateTwin it overlaps.
        #[cfg(test)]
        let rd_neg = self.neg_sl & 16 != 0;
        #[cfg(not(test))]
        let rd_neg = false;

        for &(sid, si) in holders.as_slice() {
            let (reclaim, jobs_eq_next) = match self.stor(sid) {
                Some(st) => {
                    let sl = &st.slots[si as usize];
                    let st_p = sl.state[part];
                    ((sl.marking & bit) != 0 && (st_p == PartState::Gpu || (is_write && st_p == PartState::Both)), sl.jobs[part] == next_handed)
                }
                None => continue,
            };
            if reclaim {
                if let Some(st) = self.stor_mut(sid) {
                    let sl = &mut st.slots[si as usize];
                    sl.marking &= !bit;
                    sl.snap[part] = sl.merge[part];
                    sl.merge[part] = 0;
                    sl.merge_coal &= !bit;
                }
                self.set_part_state(sid, si as usize, part, PartState::Cpu);
                self.push_todo(sid, si);
            }
            let (st_p, busy_p, removed, wg) = match self.stor(sid) {
                Some(st) => (st.slots[si as usize].state[part], (st.slots[si as usize].busy & bit) != 0, st.removed, st.write_gen),
                None => continue,
            };
            data |= matches!(st_p, PartState::Both | PartState::Cpu | PartState::Gpu);
            meta |= st_p == PartState::Meta;
            waits |= busy_p;
            if st_p == PartState::Meta {
                let st = self.stor(sid).unwrap();
                let sl = &st.slots[si as usize];
                if !is_write {
                    if rd_acc.is_none_or(|(lo, hi)| sl.overlaps_in_page(st.layout.va, part, lo, hi)) { rd_meta_overlap = true; }
                } else if wr_acc.is_none_or(|(lo, hi)| sl.overlaps_in_page(st.layout.va, part, lo, hi)) {
                    wr_meta_overlap = true;
                }
            }
            if let Some(st) = self.stor(sid).filter(|st| st.rep == Representation::SharedLinear) {
                let sl = &st.slots[si as usize];
                // A CPU store into this storage's OWN bytes (an unknown range counts) in a Both part whose readers were
                // not waited for: a texture the CPU writes. Every such store would drain the readers again, so it flips
                // to PrivateTwin now. The host then swaps its texture FIRST and waits for every ticket in flight, which
                // covers all readers of the shared texture; the retry grants the store. A Gpu part first waits for its
                // writer and flips at the retry; Cpu parts never fault.
                let own = is_write && !st.removed && match sl_acc {
                    Some((lo, hi)) => sl.overlaps_in_page(st.layout.va, part, lo, hi),
                    None => sl.span_lo[part] < sl.span_hi[part],
                };
                let wr_ok = self.sl_part_wr_ok(st, sl, bit);
                let flip = own && st_p == PartState::Both && !wr_ok;
                // With `sl_direct_read` a read needs no wait: every GPU write is in guest memory before the guest's
                // fence. Only a write waits.
                let direct = !is_write && self.sl_direct_read;
                // Remember that the CPU reads GPU-written bytes of this storage.
                if !is_write && st_p == PartState::Gpu && !st.removed && sl.span_lo[part] < sl.span_hi[part] {
                    let read_ov = fbytes == 0
                        || sl.overlaps_in_page(
                            st.layout.va,
                            part,
                            fva % MEM_PAGE,
                            (fva % MEM_PAGE).saturating_add(u64::from(fbytes)),
                        );
                    if read_ov && !sl_gpu_readers.contains(&sid) {
                        sl_gpu_readers.push(sid);
                    }
                }
                if st_p == PartState::Gpu && !direct {
                    sl_items.push((sid, si, wg, false));
                } else if is_write && st_p == PartState::Both && !wr_ok && !st.removed
                    && sl.part_va(part) < st.layout.va.saturating_add(st.layout.bytes)
                    && (!sl_acc_neg || sl_acc.is_none_or(|(lo, hi)| sl.overlaps_in_page(st.layout.va, part, lo, hi)))
                {
                    // The grant is the WHOLE part. A store beside the storage's bytes must wait for its readers too, or
                    // the CPU's next store into the storage's own bytes would run unprotected under a GPU reader. Stores
                    // that can stay by hand never get here.
                    sl_items.push((sid, si, wg, true));
                    sl_readers = true;
                    if flip {
                        sl_flip.push((sid, si));
                    } else if is_write && !own {
                        sl_nbr_flip.push((sid, si));
                    }
                }
                continue;
            }
            // A flipped storage whose old texture may still be read in flight: a store into its Both bytes, or a grant
            // over them, waits for those readers first.
            if is_write && st_p == PartState::Both {
                let st = self.stor(sid).unwrap();
                let sl = &st.slots[si as usize];
                if st.sl_old_readers && !st.removed && sl.span_lo[part] < sl.span_hi[part] && !old_rd_neg {
                    sl_items.push((sid, si, wg, true));
                    sl_readers = true;
                    continue;
                }
            }
            if jobs_eq_next && !reclaim {
                if st_p == PartState::Gpu {
                    self.set_part_state(sid, si as usize, part, if removed { PartState::None } else { PartState::Both });
                    data = true;
                }
            } else if st_p == PartState::Gpu {
                newer = true;
                if with.len() < 256 { with.push((sid, si, wg)); }
            }
        }

        if meta && !data && !self.outside_data { return TouchBeginResult::MetadataFault; }
        if waits { return TouchBeginResult::WaitTurn; }
        // Never take slot.busy on addresses whose mapping exec is about to change; wait on `t->turn` instead.
        if !self.map_fenced_vas.is_empty() {
            let fenced_sl = sl_items.iter().any(|&(sid, si, _, _)| {
                self.stor(sid).is_some_and(|st| self.is_va_map_fenced(st.slots[si as usize].va))
            });
            let fenced_rb = with.iter().any(|&(sid, si, _)| {
                self.stor(sid).is_some_and(|st| self.is_va_map_fenced(st.slots[si as usize].va))
            });
            if fenced_sl || fenced_rb {
                return TouchBeginResult::WaitTurn;
            }
        }
        // The CPU's read of a SharedLinear Gpu part got past the waits.
        for sid in sl_gpu_readers {
            if let Some(st) = self.stor_mut(sid) {
                if st.rep == Representation::SharedLinear {
                    st.sl_cpu_reads_gpu = true;
                }
            }
        }

        // A read by hand in a part that also holds a disjoint `Gpu` storage: wait only for SharedLinear storages it
        // overlaps, then finish it by hand with the part still protected, so the others need no export or wait. An
        // unknown range, or one that overlaps a `Gpu` PrivateTwin, takes the export.
        if let Some((lo, hi)) = rd_acc.filter(|_| (newer || !sl_items.is_empty()) && !rd_meta_overlap && with.len() < 256) {
            let pt_overlap = !rd_neg && with.iter().any(|&(sid, si, _)| {
                self.stor(sid).is_none_or(|st| st.slots[si as usize].overlaps_in_page(st.layout.va, part, lo, hi))
            });
            if !pt_overlap {
                let ov: Vec<(StorId, u32, u64)> = sl_items.iter().copied().filter(|&(sid, si, _, _)| {
                    self.stor(sid).is_none_or(|st| st.slots[si as usize].overlaps_in_page(st.layout.va, part, lo, hi))
                }).map(|(sid, si, wg, _)| (sid, si, wg)).collect();
                if !ov.is_empty() { return self.sl_arm_wait(&ov, page, part, false, false); }
                self.sl_stats[SL_NBR_PT_READ_SKIPPED] += 1;
                return TouchBeginResult::ByHand;
            }
        }

        // The same for a write by hand into `[lo, hi)` that overlaps no `Gpu` PrivateTwin and no `Meta` holder:
        // - Wait only for SharedLinear storages it overlaps. The others stay protected, because the part gets no MEM_W.
        // - Check that every overlapped writable `Both` PrivateTwin can get a snapshot.
        // - Change only the overlapped holders (`Both` or `Stale` -> `Cpu`) and return `ByHand`.
        // - A `Stale` PrivateTwin that shares bytes with a `Gpu` holder stays `Stale` (`owe`): only the stored bytes are uploaded to it
        //   by the next sync, and nothing has to come home.
        let mut why = if wr_acc.is_none() { STORE_WAIT_NO_HAND } else if wr_meta_overlap { STORE_WAIT_META } else { STORE_WAIT_OTHER };
        if let Some((lo, hi)) = wr_acc.filter(|_| (newer || !sl_items.is_empty()) && !wr_meta_overlap && with.len() < 256) {
            let pt_gpu_overlap = with.iter().any(|&(sid, si, _)| {
                self.stor(sid).is_none_or(|st| st.slots[si as usize].overlaps_in_page(st.layout.va, part, lo, hi))
            });
            // If an overlapped holder that would become `Cpu` shares bytes with a `Gpu` storage, its later upload or
            // snapshot would read old guest bytes. Then the `Gpu` storage must be exported or waited for first.
            if pt_gpu_overlap { why = STORE_WAIT_TWIN; }
            let stor_gpu_alias = !pt_gpu_overlap && holders.as_slice().iter().any(|&(sid, si)| {
                if self.may_owe(sid, si, part, lo, hi) { return false; }
                self.stor(sid).is_some_and(|st| {
                    let sl = &st.slots[si as usize];
                    let st_p = sl.state[part];
                    if !matches!(st_p, PartState::Both | PartState::Stale) || (st_p == PartState::Stale && st.removed) {
                        return false;
                    }
                    if !sl.overlaps_in_page(st.layout.va, part, lo, hi) {
                        return false;
                    }
                    let (alo, ahi) = sl.span_in_page(st.layout.va, part);
                    alo < ahi
                        && (with.iter().any(|&(gsid, gsi, _)| {
                            self.stor(gsid).is_none_or(|gst| gst.slots[gsi as usize].overlaps_in_page(gst.layout.va, part, alo, ahi))
                        }) || sl_items.iter().any(|&(ssid, ssi, _, readers)| {
                            !readers
                                && !(ssid == sid && ssi == si)
                                && self.stor(ssid).is_none_or(|sst| sst.slots[ssi as usize].overlaps_in_page(sst.layout.va, part, alo, ahi))
                        }))
                })
            });
            if stor_gpu_alias {
                let stale = holders.as_slice().iter().any(|&(sid, si)| self.stor(sid).is_some_and(|st| {
                    let sl = &st.slots[si as usize];
                    sl.state[part] == PartState::Stale && !st.removed && sl.overlaps_in_page(st.layout.va, part, lo, hi)
                }));
                why = if stale { STORE_WAIT_STALE } else { STORE_WAIT_BOTH };
            }
            if !pt_gpu_overlap && !stor_gpu_alias {
                let ov_sl: Vec<(StorId, u32, u64, bool)> = sl_items.iter().copied().filter(|&(sid, si, _, _)| {
                    self.stor(sid).is_none_or(|st| st.slots[si as usize].overlaps_in_page(st.layout.va, part, lo, hi))
                }).collect();
                if !ov_sl.is_empty() {
                    self.stale_n[STORE_WAIT_OWN] += 1;
                    for &(sid, si) in &sl_flip {
                        if !self.stor(sid).is_none_or(|st| st.slots[si as usize].overlaps_in_page(st.layout.va, part, lo, hi)) {
                            continue;
                        }
                        if self.sl_keep_write(sid, si, part) {
                            #[cfg(test)]
                            if self.neg_sl & 8192 != 0 {
                                for &(s2, si2, _, _) in &ov_sl {
                                    if s2 != sid { continue; }
                                    if let Some(st) = self.stor_mut(s2) { st.slots[si2 as usize].sl_wr_ok |= bit; }
                                }
                                return TouchBeginResult::WaitTurn;
                            }
                            continue;
                        }
                        if self.sl_flip_private(sid) { self.sl_stats[SL_CPU_WRITE_TO_PRIVATE] += 1; }
                        #[cfg(test)]
                        if self.neg_sl & 32 != 0 {
                            if let Some(st) = self.stor_mut(sid) { st.sl_old_readers = false; }
                            return TouchBeginResult::WaitTurn;
                        }
                    }
                    let ov_readers = ov_sl.iter().any(|&(_, _, _, r)| r);
                    let ov_items: Vec<(StorId, u32, u64)> = ov_sl.iter().map(|&(s, i, w, _)| (s, i, w)).collect();
                    return self.sl_arm_wait(&ov_items, page, part, true, ov_readers);
                }
                let needs_snap = holders.as_slice().iter().any(|&(sid, si)| {
                    self.stor(sid).is_some_and(|st| {
                        let sl = &st.slots[si as usize];
                        sl.state[part] == PartState::Both
                            && st.writable
                            && st.rep != Representation::SharedLinear
                            && sl.overlaps_in_page(st.layout.va, part, lo, hi)
                    })
                });
                if !needs_snap || eff_part_bytes.is_some() {
                    // Planted fault: the overlapped holders are not changed.
                    #[cfg(test)]
                    let skip_apply_neg = self.neg_sl & 131072 != 0;
                    #[cfg(not(test))]
                    let skip_apply_neg = false;
                    if !skip_apply_neg {
                        self.touch_apply_store_range(page, part, Some((lo, hi)), eff_part_bytes, true);
                    }
                    self.sl_stats[SL_NBR_PT_WRITE_SKIPPED] += 1;
                    return TouchBeginResult::ByHand;
                }
            }
        }

        if is_write && (newer || !sl_items.is_empty()) { self.stale_n[why] += 1; }
        if !sl_items.is_empty() {
            for &(sid, si) in &sl_flip {
                // Keep it SharedLinear (the wait below still runs) unless it has reached its number of episodes.
                if self.sl_keep_write(sid, si, part) {
                    // Planted fault: the kept store is granted WITHOUT waiting for readers.
                    #[cfg(test)]
                    if self.neg_sl & 8192 != 0 {
                        for &(s2, si2, _, _) in &sl_items {
                            if s2 != sid { continue; }
                            if let Some(st) = self.stor_mut(s2) { st.slots[si2 as usize].sl_wr_ok |= bit; }
                        }
                        return TouchBeginResult::WaitTurn;
                    }
                    continue;
                }
                if self.sl_flip_private(sid) { self.sl_stats[SL_CPU_WRITE_TO_PRIVATE] += 1; }
                // Planted fault: the flip without the wait, so the retry grants the store under readers of the old
                // shared texture.
                #[cfg(test)]
                if self.neg_sl & 32 != 0 {
                    if let Some(st) = self.stor_mut(sid) { st.sl_old_readers = false; }
                    return TouchBeginResult::WaitTurn;
                }
            }
            // Writes beside a SharedLinear storage that have to wait for it count as episodes too. The flip comes before
            // `sl_arm_wait(..., readers=true)`, as for a write into its own bytes, so that `sl_old_readers` is right.
            for &(sid, si) in &sl_nbr_flip {
                if sl_flip.iter().any(|&(s, _)| s == sid) { continue; }
                if !self.sl_keep_nbr_write(sid, si, part) {
                    let _ = self.sl_flip_private(sid);
                }
            }
            let sl_triples: Vec<(StorId, u32, u64)> = sl_items.iter().map(|&(s, i, w, _)| (s, i, w)).collect();
            return self.sl_arm_wait(&sl_triples, page, part, is_write, sl_readers);
        }

        if newer && is_write && fbytes > 0 && (fbytes as u64) <= PART_BYTES {
            let (acc_lo, acc_hi) = (fva % MEM_PAGE, (fva % MEM_PAGE) + (fbytes as u64));
            let mut kept = Vec::with_capacity(with.len());
            for (sid, si, wg) in with {
                let (full_over, removed) = {
                    let st = self.stor(sid).unwrap();
                    let sl = &st.slots[si as usize];
                    let (slo, shi) = sl.span_in_page(st.layout.va, part);
                    ((fbytes as u64) == PART_BYTES || (slo < shi && acc_lo <= slo && acc_hi >= shi), st.removed)
                };
                if full_over {
                    self.clear_slot_snaps(sid, si as usize, part, false);
                    if removed {
                        self.set_part_state(sid, si as usize, part, PartState::None);
                    } else {
                        self.set_part_state(sid, si as usize, part, PartState::Cpu);
                        self.push_todo(sid, si);
                    }
                } else {
                    kept.push((sid, si, wg));
                }
            }
            with = kept;
            newer = !with.is_empty();
        }

        if !newer {
            if is_write { self.touch_apply_store(page, part, eff_part_bytes, true); }
            // A byte store on a shared page can dirty many independent block-compressed
            // texture views. Keep the other host pages protected until they are
            // actually touched. Bulk writes still amortize the protection change.
            let shared_byte_store = is_write && allow_by_hand && fbytes == 1
                && holders.as_slice().len() > 1
                && holders.as_slice().iter().any(|&(sid, _)| self.stor(sid).is_some_and(|st| !st.writable && st.layout.plane0_block > 1));
            let grant_mask = if shared_byte_store { bit } else {
                self.batch_grant_siblings(page, part, is_write, page_bytes)
            };
            return TouchBeginResult::Done { has_dead: !self.dead.is_empty(), grant_mask };
        }

        self.arm_readback(&with, page, part, is_write, coalesce)
    }

    /// Pins the `Gpu` parts `with` (busy + pin) and hands them to the host as one `Readback`. It takes every other clean
    /// mapped `Gpu` part of the same small storage along (`READBACK_COALESCE_MAX_STOR_BYTES`), so sequential CPU reads
    /// cost one GPU drain. Such a part is idle and has no pending CPU merge: the twin has all its newest bytes, so the
    /// export overwrites nothing of the CPU's.
    fn arm_readback(&mut self, with: &[(StorId, u32, u64)], page: u32, part: usize, is_write: bool, coalesce: bool) -> TouchBeginResult {
        let bit = 1u8 << part;
        let mut items = Vec::with_capacity(with.len());
        for &(sid, si, wg) in with {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            let stor_va = st.layout.va;
            let sl = &mut st.slots[si as usize];
            sl.busy |= bit;
            sl.h.bump();
            let (lo, hi, has_merge) = (sl.span_lo[part], sl.span_hi[part], sl.merge[part] != 0 || sl.rawm & bit != 0);
            st.pins += 1;
            items.push(CohTouchItem { stor_id: sid, slot_idx: si, page, part: part as u8, stor_va, lo, hi, write_gen: wg, has_merge });
        }
        self.touching += 1;
        if coalesce && !is_write {
            let fenced = &self.map_fenced_vas;
            for &(sid, fault_si, wg) in with {
                if items.len() >= READBACK_COALESCE_MAX_ITEMS { break; }
                let st = self.stors[sid.0 as usize].as_mut().unwrap();
                if st.removed || st.handle == 0 || st.layout.bytes > READBACK_COALESCE_MAX_STOR_BYTES { continue; }
                let stor_va = st.layout.va;
                for (si_e, sl) in st.slots.iter_mut().enumerate() {
                    let Some(pg) = sl.page else { continue };
                    if !fenced.is_empty() && fenced.iter().any(|&(_, lo, hi)| sl.va >= lo && sl.va < hi) { continue; }
                    for p_e in 0..4usize {
                        if items.len() >= READBACK_COALESCE_MAX_ITEMS { break; }
                        if si_e as u32 == fault_si && p_e == part { continue; }
                        let pbit = 1u8 << p_e;
                        if sl.state[p_e] == PartState::Gpu
                            && sl.holds[p_e] == PartState::Cpu
                            && ((sl.busy | sl.marking) & pbit) == 0
                            && sl.merge[p_e] == 0 && sl.rawm & pbit == 0
                            && sl.span_lo[p_e] < sl.span_hi[p_e]
                        {
                            sl.busy |= pbit;
                            sl.h.bump();
                            st.pins += 1;
                            items.push(CohTouchItem {
                                stor_id: sid, slot_idx: si_e as u32, page: pg, part: p_e as u8, stor_va,
                                lo: sl.span_lo[p_e], hi: sl.span_hi[p_e], write_gen: wg, has_merge: false,
                            });
                        }
                    }
                    if items.len() >= READBACK_COALESCE_MAX_ITEMS { break; }
                }
            }
        }
        TouchBeginResult::Readback { items }
    }

    /// What a readback of `items` (storage, write_gen at first touch) that waits only for producers may assume. `epoch`:
    /// the largest `rb_epoch`; every tracked GPU write to them is in an item with arrival <= epoch. `flags`:
    /// RB_SCOPE_UNKNOWN (a storage missing, removed, never stamped or poisoned), and for shared physical
    /// pages (`rb_scope_co_page`) RB_SCOPE_ALIAS_VA and RB_SCOPE_ALIAS. `wg_changed`: items whose write generation moved
    /// since the first touch.
    pub fn readback_scope(&self, items: &[(StorId, u64)]) -> (u64, u32, u32) {
        let (mut epoch, mut flags, mut wg_changed) = (0u64, 0u32, 0u32);
        if items.is_empty() { return (0, RB_SCOPE_UNKNOWN, 0); }
        for &(sid, wg) in items {
            let Some(st) = self.stor(sid) else { flags |= RB_SCOPE_UNKNOWN; continue };
            if st.removed || st.rb_epoch == 0 || st.rb_poison { flags |= RB_SCOPE_UNKNOWN; }
            if st.shared_page_slots > 0 { self.rb_scope_co_page(st, &mut epoch, &mut flags); }
            if st.write_gen != wg { wg_changed += 1; }
            epoch = epoch.max(st.rb_epoch);
        }
        (epoch, flags, wg_changed)
    }

    /// Bytes of physical page held by `slot` of `st`, as in-page offsets per part (empty parts: `lo == hi`).
    /// Slot VAs are 64 KiB aligned and guest mappings are whole 64 KiB pages, so these offsets are the same
    /// whichever guest VA reaches the page.
    #[inline]
    pub(super) fn rb_slot_ranges(st: &Stor, sl: &CohSlot) -> [(u64, u64); 4] {
        let mut r = [(0u64, 0u64); 4];
        for (p, out) in r.iter_mut().enumerate() {
            if sl.span_hi[p] > sl.span_lo[p] { *out = sl.span_in_page(st.layout.va, p); }
        }
        r
    }

    /// `readback_scope` for one storage `st` that shares physical pages. The readback copies `st`'s twin into its guest bytes and
    /// waits for (exec `rb_scoped_req`) items with arrival <= epoch, conversions in flight whose guest addresses overlap or that touch
    /// the same texture, the texture's last encoding ticket and the last page edit. What a neighbour T on the page adds:
    /// - No bytes in common: nothing. Raw writes are stamped only on storages whose bytes they overlap.
    /// - Bytes in common through the SAME guest page: its conversions and raw writes are covered already. T's epoch is folded into
    ///   `epoch`; a GPU-dirty T without an epoch gives RB_SCOPE_ALIAS.
    /// - Bytes in common through ANOTHER guest page (or `st` maps the page twice): the test by address misses T's conversions, so
    ///   RB_SCOPE_ALIAS_VA: exec waits for every conversion in flight.
    fn rb_scope_co_page(&self, st: &Stor, epoch: &mut u64, flags: &mut u32) {
        for (si, sl) in st.slots.iter().enumerate() {
            let Some(pg) = sl.page else { continue };
            let Some(holders) = self.by_page.get(&pg) else { continue };
            if holders.len() < 2 { continue; }
            let mine = Self::rb_slot_ranges(st, sl);
            for &(osid, osi) in holders.iter() {
                if osid == st.id && osi as usize == si { continue; }
                let Some(ost) = self.stor(osid) else { *flags |= RB_SCOPE_ALIAS; continue };
                let Some(osl) = ost.slots.get(osi as usize) else { *flags |= RB_SCOPE_ALIAS; continue };
                let theirs = Self::rb_slot_ranges(ost, osl);
                let overlap = mine.iter().any(|&(a0, a1)| {
                    a1 > a0 && theirs.iter().any(|&(b0, b1)| b1 > b0 && a0 < b1 && b0 < a1)
                });
                if !overlap { continue; }
                if osl.va != sl.va { *flags |= RB_SCOPE_ALIAS_VA; }
                if ost.n_gpu > 0 {
                    if ost.rb_poison || ost.rb_epoch == 0 { *flags |= RB_SCOPE_ALIAS; }
                    *epoch = (*epoch).max(ost.rb_epoch);
                }
            }
        }
    }

    /// Whether SharedLinear storage `st` has already waited for all GPU readers in flight for a CPU write to `bit`:
    /// either this part just did (`sl_wr_ok`), or another part did (`sl_wr_all_ok`) and `st` still has queued `Cpu` work,
    /// so no submit can have run since. A part that was settled before (`sl_settled_mask`) must go through
    /// `sl_keep_write` again.
    #[inline]
    fn sl_part_wr_ok(&self, st: &Stor, sl: &CohSlot, bit: u8) -> bool {
        if (sl.sl_wr_ok & bit) != 0 { return true; }
        // Planted fault: `sl_wr_all_ok` survives `settle_slot` (ignores `queued > 0`).
        #[cfg(test)]
        if self.neg_sl & 32768 != 0 && st.sl_wr_all_ok && (sl.sl_settled_mask & bit) == 0 { return true; }
        // Planted fault: no wait while `sl_gpu_use_gen == 0`, although a GPU reader can be in flight before any GPU
        // write.
        #[cfg(test)]
        if self.neg_sl & 65536 != 0 && st.sl_gpu_use_gen == 0 { return true; }
        self.sl_keep_on_write > 0
            && st.sl_wr_all_ok
            && st.queued > 0
            && st.n_cpu > 0
            && (sl.sl_settled_mask & bit) == 0
    }

    /// Whether a write grant of `part` would first have to wait for GPU readers: of a SharedLinear holder with bytes in
    /// it (Both, readers not waited for), or of a flipped one with old readers.
    pub(super) fn sl_order_in_part(&self, holders: &[(StorId, u32)], part: usize) -> bool {
        let bit = 1u8 << part;
        holders.iter().any(|&(sid, si)| {
            self.stor(sid).is_some_and(|st| {
                let sl = &st.slots[si as usize];
                !st.removed && sl.span_lo[part] < sl.span_hi[part] && sl.state[part] == PartState::Both
                    && ((st.rep == Representation::SharedLinear && !self.sl_part_wr_ok(st, sl, bit)) || st.sl_old_readers)
            })
        })
    }

    /// Whether a SharedLinear holder with bytes in `part` has a pending writer (Gpu).
    pub(super) fn sl_gpu_in_part(&self, holders: &[(StorId, u32)], part: usize) -> bool {
        holders.iter().any(|&(sid, si)| {
            self.stor(sid).is_some_and(|st| {
                let sl = &st.slots[si as usize];
                st.rep == Representation::SharedLinear && sl.span_lo[part] < sl.span_hi[part] && sl.state[part] == PartState::Gpu
            })
        })
    }

    /// Pins `items` (busy + pin, like a readback) and hands them to the host as one `SharedWait`.
    fn sl_arm_wait(&mut self, items: &[(StorId, u32, u64)], page: u32, part: usize, is_write: bool, readers: bool) -> TouchBeginResult {
        let bit = 1u8 << part;
        let mut out = Vec::with_capacity(items.len());
        for &(sid, si, wg) in items {
            let Some(st) = self.stor_mut(sid) else { continue };
            let va = st.layout.va;
            let sl = &mut st.slots[si as usize];
            sl.busy |= bit;
            sl.h.bump();
            let (lo, hi) = (sl.span_lo[part], sl.span_hi[part]);
            st.pins += 1;
            out.push(CohTouchItem { stor_id: sid, slot_idx: si, page, part: part as u8, stor_va: va, lo, hi, write_gen: wg, has_merge: false });
        }
        self.touching += 1;
        self.sl_stats[if is_write { SL_WAIT_WRITE } else { SL_WAIT_READ }] += 1;
        TouchBeginResult::SharedWait { items: out, readers }
    }

    /// The host waited for the producers of a `SharedWait` (with `readers`: also for readers in flight). `ok` = 0: a
    /// producer FAILED, so its bytes are uncertain. They are published all the same, since the guest has nothing else to
    /// read, but counted (SL_FAILED) and logged by the host. A Gpu part that was marked again during the wait stays Gpu:
    /// the retry waits for that writer too. Returns the parts published.
    pub fn touch_shared_done(&mut self, items: &[(StorId, u32, usize, u64)], readers: bool, ok: bool) -> u32 {
        self.touching = self.touching.saturating_sub(1);
        if !ok { self.sl_stats[SL_FAILED] += 1; }
        #[cfg(test)]
        let ignore_wg = self.neg_sl & 2 != 0;
        #[cfg(not(test))]
        let ignore_wg = false;
        let mut published = 0u32;
        for &(sid, si, part, wg) in items {
            if part >= 4 { continue; }
            let bit = 1u8 << part;
            let Some(st) = self.stor_mut(sid) else { continue };
            let (removed, cur_wg, is_sl) = (st.removed, st.write_gen, st.rep == Representation::SharedLinear);
            st.pins = st.pins.saturating_sub(1);
            // The wait began after the swap of a flipped storage's texture (`sl_wait_begin`), so every ticket that could
            // read the old shared one has ended.
            let arm = st.slots.get(si as usize).is_some_and(|sl| (sl.sl_old_arm & bit) != 0);
            if let Some(sl) = st.slots.get_mut(si as usize) { sl.sl_old_arm &= !bit; }
            if readers && arm && !is_sl && st.sl_old_readers && !st.sl_detach_pending {
                st.sl_old_readers = false;
            }
            let was_failed = st.sl_failed && is_sl;
            if was_failed { st.sl_failed = false; }
            if was_failed { self.sl_stats[SL_FAILED] += 1; }
            let Some(st) = self.stor_mut(sid) else { continue };
            let Some(sl) = st.slots.get_mut(si as usize) else { continue };
            sl.busy &= !bit;
            sl.h.bump();
            let s = sl.state[part];
            if readers && is_sl && cur_wg == wg && matches!(s, PartState::Both | PartState::Gpu) { sl.sl_wr_ok |= bit; }
            if s != PartState::Gpu { continue; }
            if cur_wg != wg && !ignore_wg { self.sl_stats[SL_WG_RETRY] += 1; continue; }
            // Flipped to PrivateTwin meanwhile: the Gpu part now needs a readback, which the retry does.
            if !is_sl { continue; }
            self.set_part_state_why(sid, si as usize, part, if removed { PartState::None } else { PartState::Both }, 8);
            self.sl_stats[SL_EXPORTS_SKIPPED] += 1;
            published += 1;
        }
        published
    }

    /// The host is about to wait for a SharedWait's items: notes each flipped item whose swap is done NOW, because this
    /// wait covers every ticket that could read its old texture. While a swap is pending nothing is noted, and the next
    /// write waits again.
    pub fn sl_wait_begin(&mut self, items: &[(StorId, u32, usize)]) {
        for &(sid, si, part) in items {
            if part >= 4 { continue; }
            let Some(st) = self.stor_mut(sid) else { continue };
            let ok = st.sl_old_readers && !st.sl_detach_pending && st.rep == Representation::PrivateTwin;
            if let Some(sl) = st.slots.get_mut(si as usize) {
                if ok { sl.sl_old_arm |= 1u8 << part; } else { sl.sl_old_arm &= !(1u8 << part); }
            }
        }
    }

    /// A CPU store into SharedLinear `sid`'s own bytes at `(si, part)` is about to wait for its readers. It counts as an
    /// episode only if the GPU wrote `sid` since the last CPU write, or if this part was settled by a sync before and is
    /// now written again. The parts of one long memset count as one at most, so filling a surface at boot doesn't use up
    /// `sl_keep_on_write`. Returns true to stay SharedLinear, false to flip.
    fn sl_keep_write(&mut self, sid: StorId, si: u32, part: usize) -> bool {
        let keep = self.sl_keep_on_write;
        if keep == 0 { return false; }
        let Some(st) = self.stor_mut(sid) else { return false };
        if st.rep != Representation::SharedLinear { return false; }
        let bit = 1u8 << part;
        let part_rewritten = st.slots.get(si as usize).is_some_and(|sl| (sl.sl_settled_mask & bit) != 0);
        let gpu_used_since_write = st.sl_gpu_use_gen > 0 && st.sl_gpu_use_gen != st.sl_last_write_gpu_gen;
        if gpu_used_since_write || part_rewritten {
            if part_rewritten && !gpu_used_since_write {
                // Advance the generation, so the other pages of this rewrite don't count again.
                st.sl_gpu_use_gen = st.sl_gpu_use_gen.wrapping_add(1).max(1);
            }
            st.sl_last_write_gpu_gen = st.sl_gpu_use_gen;
            for sl in &mut st.slots { sl.sl_settled_mask = 0; }
            st.sl_kw_waits = st.sl_kw_waits.saturating_add(1);
        }
        // A storage whose GPU-written bytes the CPU reads stays SharedLinear.
        if st.sl_kw_waits >= keep && !st.sl_cpu_reads_gpu { return false; }
        self.sl_stats[SL_CPU_WRITE_KEPT] += 1;
        true
    }

    /// The same for a CPU write beside SharedLinear `sid`'s bytes that has to wait for `Both` part `(si, part)`. Returns
    /// true to stay SharedLinear, false to flip once `sl_nbr_waits >= sl_keep_on_write` and not `sl_cpu_reads_gpu`.
    fn sl_keep_nbr_write(&mut self, sid: StorId, si: u32, part: usize) -> bool {
        let keep = self.sl_keep_on_write;
        let thresh = if keep == 0 { SL_KEEP_ON_WRITE_DEFAULT } else { keep };
        let Some(st) = self.stor_mut(sid) else { return false };
        if st.rep != Representation::SharedLinear { return false; }
        let bit = 1u8 << part;
        let part_rewritten = st.slots.get(si as usize).is_some_and(|sl| (sl.sl_settled_mask & bit) != 0);
        let first_nbr_wait = st.sl_nbr_waits == 0;
        let gpu_used_since_wait = st.sl_gpu_use_gen > 0 && st.sl_gpu_use_gen != st.sl_last_nbr_wait_gpu_gen;
        if first_nbr_wait || gpu_used_since_wait || part_rewritten {
            if part_rewritten && !gpu_used_since_wait {
                st.sl_gpu_use_gen = st.sl_gpu_use_gen.wrapping_add(1).max(1);
            }
            st.sl_last_nbr_wait_gpu_gen = st.sl_gpu_use_gen;
            for sl in &mut st.slots { sl.sl_settled_mask = 0; }
            st.sl_nbr_waits = st.sl_nbr_waits.saturating_add(1);
        }
        if st.sl_nbr_waits >= thresh && !st.sl_cpu_reads_gpu { return false; }
        true
    }

    /// 0 = flip on the first own-bytes CPU write, N = on the Nth change from GPU use to CPU write. Safe at any time: it only decides future flips.
    pub fn set_sl_keep_on_write(&mut self, n: u32) { self.sl_keep_on_write = n; }
    #[inline] pub fn sl_keep_on_write(&self) -> u32 { self.sl_keep_on_write }

    /// The `SL_*` counters.
    pub fn sl_stats(&self) -> [u64; SL_NSTATS] { self.sl_stats }

    /// Flips `sid` from SharedLinear to PrivateTwin. From now on jobs move its bytes, but none is emitted until the host
    /// has swapped the texture (`sl_detach_done`). Part states stay: at the flip guest and texture are one memory, and
    /// the swap copies the old texture in GPU order. With `sl_direct_read` the mapped `Gpu` parts must lose MEM_R,
    /// because later writers write only the private texture; the host takes these marks (`sl_take_revokes`) before the
    /// swap and before the call returns to the guest.
    pub fn sl_flip_private(&mut self, sid: StorId) -> bool {
        let direct = self.sl_direct_read;
        let Some(st) = self.stor_mut(sid) else { return false };
        if st.rep != Representation::SharedLinear { return false; }
        st.rep = Representation::PrivateTwin;
        st.sl_was = true;
        st.sl_old_readers = !st.removed;
        st.sl_detach_pending = !st.removed && st.handle != 0;
        st.sl_wr_all_ok = false;
        let pending = st.sl_detach_pending;
        for sl in &mut st.slots { sl.sl_wr_ok = 0; sl.sl_faulted_mask = 0; sl.sl_settled_mask = 0; }
        let gpu_mapped = direct && !st.removed && st.n_gpu > 0;
        self.sl_stats[SL_TO_PRIVATE] += 1;
        if pending && !self.sl_detached.contains(&sid) { self.sl_detached.push(sid); }
        // Planted fault: the flipped storage's Gpu parts keep MEM_R.
        #[cfg(test)]
        let gpu_mapped = gpu_mapped && self.neg_sl & 256 == 0;
        if gpu_mapped && !self.sl_revoke.contains(&sid) { self.sl_revoke.push(sid); }
        true
    }

    /// The no-read marks for the mapped `Gpu` parts of every flipped storage, and their count. The host applies them
    /// before anything can be encoded against the private texture.
    pub fn sl_take_revokes(&mut self, marks: &mut Vec<CohMark>) -> u32 {
        let mut n = 0u32;
        for sid in std::mem::take(&mut self.sl_revoke) {
            let Some(st) = self.stor(sid) else { continue };
            let mut v: Vec<(u32, usize)> = Vec::new();
            for sl in &st.slots {
                let Some(pg) = sl.page else { continue };
                for p in 0..4usize { if sl.state[p] == PartState::Gpu { v.push((pg, p)); } }
            }
            for (pg, p) in v { self.want_mark(Some(pg), p, marks); n += 1; }
        }
        self.sl_stats[SL_FLIP_REVOKES] += u64::from(n);
        n
    }

    /// Whether any such marks are pending.
    pub fn sl_revokes_pending(&self) -> bool { !self.sl_revoke.is_empty() }

    /// Always on in the game; tests set both. Set it before the first SharedLinear storage exists: later it returns
    /// false, because old protections would remain.
    pub fn set_sl_direct_read(&mut self, on: bool) -> bool {
        if on == self.sl_direct_read { return true; }
        if self.stors.iter().flatten().any(|st| st.rep == Representation::SharedLinear) { return false; }
        self.sl_direct_read = on;
        true
    }
    #[inline] pub fn sl_direct_read(&self) -> bool { self.sl_direct_read }

    /// The flipped storages whose texture the host must swap: (storage id, exec handle).
    pub fn sl_take_detached(&mut self) -> Vec<(StorId, u32)> {
        let v = std::mem::take(&mut self.sl_detached);
        v.into_iter().filter_map(|sid| self.stor(sid).filter(|st| st.sl_detach_pending).map(|st| (sid, st.handle))).collect()
    }

    /// The host swapped `sid`'s texture for a private one, or gave up: with `swapped` false it stays pending, so no job
    /// ever goes to the shared texture. Its Cpu parts are queued for the next sync.
    pub fn sl_detach_done(&mut self, sid: StorId, swapped: bool) {
        let nslots = match self.stor_mut(sid) {
            Some(st) if st.sl_detach_pending && swapped => { st.sl_detach_pending = false; st.slots.len() }
            _ => return,
        };
        for si in 0..nslots {
            let any_cpu = self.stor(sid).is_some_and(|st| st.slots[si].page.is_some() && st.slots[si].state.contains(&PartState::Cpu));
            if any_cpu { self.push_todo(sid, si as u32); }
        }
        self.sync_demat_membership(sid);
    }

    /// `sl_detach_done` for every storage of exec handle `handle` that waits for its swap. Returns how many.
    pub fn sl_detach_done_handle(&mut self, handle: u32, swapped: bool) -> u32 {
        if handle == 0 { return 0; }
        let sids: Vec<StorId> = self.stors.iter().flatten()
            .filter(|st| st.handle == handle && st.sl_detach_pending).map(|st| st.id).collect();
        self.sl_detached.retain(|s| !sids.contains(s));
        for &sid in &sids { self.sl_detach_done(sid, swapped); }
        sids.len() as u32
    }

    /// Flips every SharedLinear storage of exec handle `handle` (the host needs a usage or binding that a shared texture
    /// can't have). Returns how many.
    pub fn sl_flip_handle(&mut self, handle: u32) -> u32 {
        if handle == 0 { return 0; }
        let sids: Vec<StorId> = self.stors.iter().flatten()
            .filter(|st| st.handle == handle && st.rep == Representation::SharedLinear).map(|st| st.id).collect();
        let mut n = 0;
        for sid in sids { if self.sl_flip_private(sid) { n += 1; } }
        n
    }

    /// Whether storage `sid` is SharedLinear: wait for it, never a job.
    pub fn stor_is_shared_linear(&self, sid: StorId) -> bool {
        self.stor(sid).is_some_and(|st| st.rep == Representation::SharedLinear)
    }

    pub fn touch_readback_done(&mut self, part: usize, ticket: u64, items: &[(StorId, u32, u64)]) {
        let expanded: Vec<(StorId, u32, usize, u64)> =
            items.iter().map(|&(sid, si, wg)| (sid, si, part, wg)).collect();
        self.touch_readback_done_parts(ticket, &expanded);
    }

    /// Ticket `by` has ended and brought the bytes of these parts to guest memory. 0: no export ran.
    pub fn home_by(&mut self, by: u64, parts: impl Iterator<Item = (StorId, u32, usize)>) {
        for (sid, si, part) in parts {
            if let Some(h) = self.stor_mut(sid).and_then(|st| st.slots.get_mut(si as usize)).and_then(|sl| sl.home.get_mut(part)) { *h = by.max(*h); }
        }
    }

    pub fn touch_readback_done_parts(&mut self, ticket: u64, items: &[(StorId, u32, usize, u64)]) {
        self.touching = self.touching.saturating_sub(1);
        self.home_by(ticket, items.iter().map(|&(sid, si, part, _)| (sid, si, part)));
        for &(sid, si, part, wg) in items {
            if part >= 4 { continue; }
            let bit = 1u8 << part;
            let newer = self.raw_over.get(&(sid, si, part as u8)).is_some_and(|v| v.iter().any(|r| !r.given));
            let change = self.stor_mut(sid).and_then(|st| {
                let sl = st.slots.get_mut(si as usize)?;
                let s = sl.state[part];
                sl.busy &= !bit;
                sl.h.bump();
                st.pins = st.pins.saturating_sub(1);
                if !matches!(s, PartState::Gpu | PartState::Both) { return None; }
                // `newer`: written by address while the readback was on its way. The part is read back once more.
                let to = if st.write_gen != wg || newer { PartState::Gpu } else if st.removed { PartState::None } else { PartState::Both };
                (to != s).then_some(to)
            });
            if let Some(to) = change {
                // A pending CPU merge that the readback did not use (no part bytes) must not outlive the part.
                if to != PartState::Gpu && self.stor(sid).is_some_and(|st| st.slots[si as usize].gmerge & bit != 0) {
                    self.clear_slot_snaps(sid, si as usize, part, false);
                }
                self.set_part_state_why(sid, si as usize, part, to, 8);
            }
        }
    }

    fn touch_apply_store(
        &mut self, page: u32, part: usize, part_bytes: Option<&[u8; 16384]>, is_fault_part: bool,
    ) {
        self.touch_apply_store_range(page, part, None, part_bytes, is_fault_part);
    }

    fn touch_apply_store_range(
        &mut self, page: u32, part: usize, range: Option<(u64, u64)>, part_bytes: Option<&[u8; 16384]>,
        is_fault_part: bool,
    ) {
        let Some(holders) = self.by_page.get(&page).map(|v| SmallHolders::from_slice(v)) else { return };
        let bit = 1u8 << part;
        let keep_on = self.sl_keep_on_write > 0;
        for &(sid, si) in holders.as_slice() {
            let (st_p, writable, removed, overlaps) = match self.stor(sid) {
                Some(st) => {
                    let sl = &st.slots[si as usize];
                    let ov = range.is_none_or(|(lo, hi)| sl.overlaps_in_page(st.layout.va, part, lo, hi));
                    (sl.state[part], st.writable, st.removed, ov)
                }
                None => continue,
            };
            if !overlaps { continue; }
            if is_fault_part { self.undrawn_look(UNDRAWN_STORE, sid, si as usize, part); }
            if st_p == PartState::Both {
                self.set_part_state_why(sid, si as usize, part, PartState::Cpu, 7);
                self.push_todo(sid, si);
                // No snapshot for a SharedLinear storage: guest and texture are one memory.
                let is_sl = self.stor(sid).is_some_and(|st| st.rep == Representation::SharedLinear);
                if is_sl {
                    if let Some(st) = self.stor_mut(sid) {
                        let sl = &mut st.slots[si as usize];
                        let had_wr_ok = (sl.sl_wr_ok & bit) != 0;
                        sl.sl_wr_ok &= !bit;
                        if is_fault_part { sl.sl_faulted_mask |= bit; }
                        // The wait drained every GPU reader of `sid`, and `(sid, si)` is queued in `todo`: no new submit
                        // can run before `settle_slot`, which clears `sl_wr_all_ok`.
                        if had_wr_ok && !st.removed && st.queued > 0 && keep_on {
                            st.sl_wr_all_ok = true;
                        }
                    }
                } else if writable {
                    if let Some(bytes) = part_bytes {
                        let new_snap = self.snaps.take(bytes);
                        let mut old_snap = self.stor_mut(sid).map(|st| {
                            let os = st.slots[si as usize].snap[part];
                            st.slots[si as usize].snap[part] = new_snap;
                            os
                        }).unwrap_or(0);
                        self.snaps.drop_slot(&mut old_snap);
                    }
                }
            } else if st_p == PartState::Stale && !removed {
                if let Some((lo, hi)) = range.filter(|&(lo, hi)| self.may_owe(sid, si, part, lo, hi)) {
                    self.owe(sid, si, part, lo, hi);
                    continue;
                }
                self.set_part_state_why(sid, si as usize, part, PartState::Cpu, 7);
                self.push_todo(sid, si);
            }
        }
    }

    #[inline] pub fn set_stale_store(&mut self, on: bool) { self.stale_store = on; }
    pub fn stale_stats(&self) -> [u64; STALE_NSTATS] { self.stale_n }

    /// Does another holder claim (`Gpu`) bytes that this part's texture also has?
    fn gpu_claims(&self, sid: StorId, si: u32, part: usize) -> bool {
        let Some(st) = self.stor(sid) else { return false };
        let sl = &st.slots[si as usize];
        if sl.span_lo[part] >= sl.span_hi[part] { return false; }
        let (lo, hi) = sl.span_in_page(st.layout.va, part);
        sl.page.and_then(|pg| self.by_page.get(&pg)).is_some_and(|h| h.iter().any(|&(osid, osi)| {
            !(osid == sid && osi == si) && self.stor(osid).is_some_and(|o| {
                let os = &o.slots[osi as usize];
                os.state[part] == PartState::Gpu && os.overlaps_in_page(o.layout.va, part, lo, hi)
            })
        }))
    }

    /// The bytes [lo, hi) of the page in this part's texture, from its first byte, by whole elements.
    fn owed_range(st: &Stor, sl: &CohSlot, part: usize, lo: u64, hi: u64) -> Option<(u64, u64)> {
        let (slo, shi) = sl.span_in_page(st.layout.va, part);
        let (lo, hi) = (lo.max(slo), hi.min(shi));
        if sl.span_lo[part] >= sl.span_hi[part] || lo >= hi { return None; }
        let step = (st.layout.diff_step() as u64).max(1);
        let (a, b) = (sl.span_lo[part] + (lo - slo), sl.span_lo[part] + (hi - slo));
        Some(((a / step * step).max(sl.span_lo[part]), b.div_ceil(step).saturating_mul(step).min(sl.span_hi[part])))
    }

    /// May a store by hand into [lo, hi) of the page leave this part `Stale`? Only where it would have to wait: beside
    /// newer GPU bytes. Not a SharedLinear storage, or one that was: a store into those must wait for its readers.
    fn may_owe(&self, sid: StorId, si: u32, part: usize, lo: u64, hi: u64) -> bool {
        if !self.stale_store { return false; }
        let Some(st) = self.stor(sid) else { return false };
        let sl = &st.slots[si as usize];
        if st.removed || st.rep != Representation::PrivateTwin || st.sl_old_readers || st.sl_detach_pending
            || sl.state[part] != PartState::Stale { return false; }
        let Some((a, b)) = Self::owed_range(st, sl, part, lo, hi) else { return false };
        let room = self.owed.get(&(sid, si, part as u8))
            .is_none_or(|o| o.new.len() < OWED_MAX || o.new.iter().any(|r| r.0 <= b && a <= r.1));
        room && self.gpu_claims(sid, si, part)
    }

    /// Notes the store for the next sync. The part keeps its state and its protection.
    fn owe(&mut self, sid: StorId, si: u32, part: usize, lo: u64, hi: u64) {
        let Some(st) = self.stor(sid) else { return };
        let sl = &st.slots[si as usize];
        let mut at = vec![(lo, hi)];
        if sl.aged & (1u8 << part) == 0 {
            // The texture lacks more than this store: all it has in the part, but for what a newer one claims.
            let mut rest = vec![sl.span_in_page(st.layout.va, part)];
            for &(osid, osi) in sl.page.and_then(|pg| self.by_page.get(&pg)).into_iter().flatten() {
                let Some(o) = self.stor(osid).filter(|_| !(osid == sid && osi == si)) else { continue };
                let os = &o.slots[osi as usize];
                if os.state[part] != PartState::Gpu || os.span_lo[part] >= os.span_hi[part] { continue; }
                let (l, h) = os.span_in_page(o.layout.va, part);
                rest = rest.into_iter().flat_map(|(a, b)| [(a, b.min(l)), (a.max(h), b)]).filter(|r| r.0 < r.1).collect();
            }
            at.extend(rest);
        }
        let ranges: Vec<(u64, u64)> = at.into_iter().filter_map(|(l, h)| Self::owed_range(st, sl, part, l, h)).collect();
        let new = &mut self.owed.entry((sid, si, part as u8)).or_default().new;
        let mut all = true;
        for (a, b) in ranges { all &= owed_add(new, a, b); }
        if all {
            if let Some(st) = self.stor_mut(sid) { st.slots[si as usize].aged |= 1u8 << part; }
        }
        self.stale_n[STALE_LEFT] += 1;
        self.push_todo(sid, si);
    }

    /// Does any part have stores that wait for a sync or an upload?
    pub fn owes(&self) -> bool { !self.owed.is_empty() }

    fn owed_new(&self, sid: StorId, si: u32, part: usize) -> bool {
        !self.owed.is_empty() && self.owed.get(&(sid, si, part as u8)).is_some_and(|o| !o.new.is_empty())
    }

    fn owed_give(&mut self, sid: StorId, si: u32, part: usize) {
        if let Some(o) = self.owed.get_mut(&(sid, si, part as u8)) { let n = std::mem::take(&mut o.new); o.given.extend(n); }
    }

    /// Takes the ranges no sync has seen.
    fn owed_late(&mut self, sid: StorId, si: u32, part: usize) -> Vec<(u64, u64)> {
        if self.owed.is_empty() { return Vec::new(); }
        self.owed.get_mut(&(sid, si, part as u8)).map_or(Vec::new(), |o| std::mem::take(&mut o.new))
    }

    /// The ranges to upload now. A store since the sync looked is not among them: it has its own turn.
    pub(super) fn owed_take(&mut self, sid: StorId, si: u32, part: usize) -> Vec<(u64, u64)> {
        if self.owed.is_empty() { return Vec::new(); }
        let k = (sid, si, part as u8);
        let Some(o) = self.owed.get_mut(&k) else { return Vec::new() };
        let v = std::mem::take(&mut o.given);
        if o.new.is_empty() { self.owed.remove(&k); }
        self.stale_n[STALE_UPLOADED] += v.len() as u64;
        v
    }

    /// `keep_given`: what a sync has taken goes into the texture in front of the work that claims the part now.
    fn owed_drop(&mut self, sid: StorId, si: usize, part: usize, keep_given: bool) {
        if self.owed.is_empty() { return; }
        let k = (sid, si as u32, part as u8);
        if let Some(o) = self.owed.get_mut(&k) {
            o.new.clear();
            if !keep_given || o.given.is_empty() { self.owed.remove(&k); }
        }
    }

    /// For the log, who has the bytes of a store that waited: [textures under it, the first one's address, bytes, state,
    /// shared, format, width << 32 | height, address and bytes of a newer one that shares the part].
    pub fn store_who(&self, page: u32, part: usize, lo: u64, hi: u64) -> [u64; 9] {
        let mut w = [0u64; 9];
        let Some(h) = self.by_page.get(&page) else { return w };
        for &(sid, si) in h {
            let Some(st) = self.stor(sid) else { continue };
            let sl = &st.slots[si as usize];
            if sl.state[part] == PartState::Gpu && w[7] == 0 { w[7] = st.layout.va; w[8] = st.layout.bytes; }
            if sl.state[part] == PartState::None || !sl.overlaps_in_page(st.layout.va, part, lo, hi) { continue; }
            w[0] += 1;
            if w[0] > 1 { continue; }
            w[1] = st.layout.va;
            w[2] = st.layout.bytes;
            w[3] = sl.state[part] as u64;
            w[4] = u64::from(st.rep == Representation::SharedLinear);
            w[5] = u64::from(st.layout.format);
            w[6] = u64::from(st.layout.width) << 32 | u64::from(st.layout.height);
        }
        w
    }

    /// The parts of `page` that can be granted in the same `mprotect`, as a 4-bit mask.
    fn batch_grant_siblings(
        &mut self, page: u32, fault_part: usize, is_write: bool, page_bytes: Option<&[u8; 65536]>,
    ) -> u8 {
        let mut mask = 1u8 << fault_part;
        let Some(holders) = self.by_page.get(&page).filter(|v| !v.is_empty()).map(|v| SmallHolders::from_slice(v)) else {
            return 0xFu8;
        };
        for sp in 0..4usize {
            if sp == fault_part { continue; }
            let sbit = 1u8 << sp;
            let (mut safe, mut need_store) = (true, false);
            for &(sid, si) in holders.as_slice() {
                let Some(st) = self.stor(sid) else { continue };
                let sl = &st.slots[si as usize];
                let st_p = sl.state[sp];
                // Not the bytes of a SharedLinear storage whose readers were not waited for.
                if is_write && st_p == PartState::Both && sl.span_lo[sp] < sl.span_hi[sp]
                    && ((st.rep == Representation::SharedLinear && !self.sl_part_wr_ok(st, sl, sbit)) || st.sl_old_readers)
                {
                    safe = false;
                    break;
                }
                if ((sl.busy | sl.marking) & sbit) != 0 || matches!(st_p, PartState::Gpu | PartState::Meta) {
                    safe = false;
                    break;
                }
                if is_write && (st_p == PartState::Both || (st_p == PartState::Stale && !st.removed)) {
                    // SharedLinear takes no CPU-store snapshot, so its sibling parts need no `page_bytes`.
                    if sl.holds[fault_part] == PartState::None
                        || (st_p == PartState::Both && st.writable && st.rep != Representation::SharedLinear && page_bytes.is_none())
                    {
                        safe = false;
                        break;
                    }
                    need_store = true;
                }
            }
            if safe {
                if is_write && need_store {
                    let sp_bytes = page_bytes.map(|pb| <&[u8; 16384]>::try_from(&pb[sp * 16384..(sp + 1) * 16384]).unwrap());
                    self.touch_apply_store(page, sp, sp_bytes, false);
                }
                mask |= sbit;
            }
        }
        mask
    }

    // A raw snapshot omits parts it cannot commit. A view must instead take them all or use the visitor.
    pub fn view_begin(&mut self, va: u64, end: u64, pages: &[u32], join_only: bool,
                      items: &mut Vec<CohRawCommitItem>, jobs: &mut Vec<CohConvertJob>) -> u32 {
        // Reasons in tex.h.
        const BUSY: u32 = 1;
        const SHARED: u32 = 2;
        const MERGE: u32 = 3;
        const MAP: u32 = 4;
        const OTHER: u32 = 5;
        let mut joined = false;
        for (i, &pg) in pages.iter().enumerate() {
            let base = (va & !(MEM_PAGE - 1)) + i as u64 * MEM_PAGE;
            if pg == MEM_NONE || self.is_va_map_fenced(base) { return MAP; }
            let lo = va.saturating_sub(base);
            let hi = (end - base).min(MEM_PAGE);
            let Some(holders) = self.by_page.get(&pg) else { continue };
            let (mut take, mut pending) = (0u8, 0u8);
            for &(sid, si) in holders {
                let Some(st) = self.stor(sid) else { continue };
                let sl = &st.slots[si as usize];
                for p in 0..4 {
                    let bit = 1u8 << p;
                    if !sl.overlaps_in_page(st.layout.va, p, lo, hi) { continue; }
                    if st.rep == Representation::SharedLinear || st.sl_detach_pending { return SHARED; }
                    if (sl.marking | sl.rawm | sl.gmerge) & bit != 0 || sl.merge[p] != 0 || sl.snap[p] != 0
                        || sl.jobs[p] == self.handed.wrapping_add(1) || self.owed.contains_key(&(sid, si, p as u8)) { return MERGE; }
                    if sl.busy & bit != 0 {
                        if sl.va == base && sl.state[p] == PartState::Gpu && take & bit == 0
                            && self.view_exports.get(&(sid, si, p as u8)) == Some(&st.write_gen) {
                            pending |= bit;
                            joined = true;
                            continue;
                        }
                        return BUSY;
                    }
                    if matches!(sl.state[p], PartState::None | PartState::Stale | PartState::Meta) { continue; }
                    if !st.writable && matches!(sl.state[p], PartState::Cpu | PartState::Both) { continue; }
                    // Boosts test virtual addresses. Two names for a page need the old wait.
                    if sl.va != base { return MAP; }
                    if pending & bit != 0 { return BUSY; }
                    if st.removed || !st.writable || st.handle == 0 || st.tex_all.is_none()
                        || sl.state[p] != PartState::Gpu || take & bit != 0 { return OTHER; }
                    take |= bit;
                }
            }
            let first = items.len();
            self.snapshot_gpu_raw_page(pg, lo, hi, items);
            if items.len() - first != take.count_ones() as usize { return OTHER; }
            // Do not export an adjacent part a second time while its first ticket owns it.
            while take != 0 {
                let a = take.trailing_zeros();
                let b = a + (take >> a).trailing_ones();
                take &= !((1u8 << b) - 1);
                let before = jobs.len();
                self.export_gpu_raw_page_peek(pg, lo.max(a as u64 * PART_BYTES), hi.min(b as u64 * PART_BYTES), jobs);
                if jobs.len() == before { return OTHER; }
            }
        }
        if items.is_empty() { return if joined { 0 } else { OTHER }; }
        if join_only { return OTHER; }
        for it in items {
            let sid = StorId(it.stor_id);
            self.note_gpu_use(sid);
            self.view_exports.insert((sid, it.slot_idx, it.part), it.write_gen);
            let st = self.stor_mut(sid).unwrap();
            let sl = &mut st.slots[it.slot_idx as usize];
            sl.busy |= 1 << it.part;
            sl.h.bump();
            st.pins += 1;
        }
        0
    }

    pub fn view_end(&mut self, items: &[CohRawCommitItem], ticket: u64, marks: &mut Vec<CohMark>) {
        self.home_by(ticket, items.iter().map(|it| (StorId(it.stor_id), it.slot_idx, it.part as usize)));
        for it in items {
            let (sid, si, p) = (StorId(it.stor_id), it.slot_idx as usize, it.part as usize);
            self.view_exports.remove(&(sid, it.slot_idx, it.part));
            let st = self.stor_mut(sid).unwrap();
            let sl = &mut st.slots[si];
            sl.busy &= !(1 << p);
            sl.h.bump();
            st.pins -= 1;
            let removed = st.removed;
            // Like the visitor, give up the claim. Both would allow another export over a later store.
            if ticket != 0 && self.raw_item_matches(it, true) {
                self.raw_drop(sid, si, p, u64::MAX);   // the next upload brings the whole part
                self.set_part_state(sid, si, p, if removed { PartState::None } else { PartState::Stale });
                if !removed { self.stor_mut(sid).unwrap().slots[si].aged |= 1 << p; }
            }
            self.want_mark(Some(it.page), p, marks);
        }
    }

    pub fn current_begin(&mut self, sid: StorId, undefined: bool) -> CurrentBeginResult {
        self.visit_begin(sid, undefined, &[])
    }

    // The comparison visitor borrows the original export's pins. No store or page edit can get between the two copies.
    pub fn visit_begin(&mut self, sid: StorId, undefined: bool, check: &[CohRawCommitItem]) -> CurrentBeginResult {
        let checking = !check.is_empty();
        let (nslots, stor_va, shared_slots) = match self.stor(sid) {
            Some(st) => (st.slots.len(), st.layout.va, st.shared_page_slots),
            None => return CurrentBeginResult::Ready { marks: Vec::new(), olds: Vec::new() },
        };
        if shared_slots == 0 {
            if !checking {
                if let Some(st) = self.stor_mut(sid) { st.pins += 1; }
            }
            return CurrentBeginResult::Ready { marks: Vec::new(), olds: Vec::new() };
        }
        let next_handed = self.handed.wrapping_add(1);
        let mut olds: Vec<(StorId, u32, usize)> = Vec::new();
        for i in 0..nslots {
            let Some(st) = self.stor(sid) else { break };
            let sl = &st.slots[i];
            let Some(holders) = sl.page.and_then(|pg| self.by_page.get(&pg)).filter(|h| h.len() > 1) else { continue };
            for p in 0..4usize {
                if sl.holds[p] != PartState::Cpu { continue; }
                let (lo, hi) = sl.span_in_page(stor_va, p);
                for &(osid, osi) in holders {
                    if osid == sid { continue; }
                    let Some(ost) = self.stor(osid) else { continue };
                    let oslot = &ost.slots[osi as usize];
                    let ost_p = oslot.state[p];
                    if oslot.holds[p] == PartState::None { continue; }
                    let (l, h) = oslot.span_in_page(ost.layout.va, p);
                    if !(l < hi && lo < h) { continue; }
                    if checking {
                        if ost_p != PartState::Gpu || oslot.rawm & (1 << p) != 0
                            || !check.iter().any(|it| it.stor_id == osid.0 && it.slot_idx == osi && it.part == p as u8
                                && Some(it.page) == oslot.page && it.write_gen == ost.write_gen) { continue; }
                    } else {
                        if ost.removed && ost_p != PartState::Gpu {
                            if self.view_exports.contains_key(&(osid, osi, p as u8)) { return CurrentBeginResult::WaitTurn; }
                            continue;
                        }
                        if (oslot.busy >> p) & 1 != 0 || self.is_va_map_fenced(oslot.va) { return CurrentBeginResult::WaitTurn; }
                    }
                    let delta = sl.va.wrapping_sub(oslot.va);
                    let covered = stor_va.wrapping_add(sl.span_lo[p]) <= ost.layout.va.wrapping_add(oslot.span_lo[p]).wrapping_add(delta)
                        && stor_va.wrapping_add(sl.span_hi[p]) >= ost.layout.va.wrapping_add(oslot.span_hi[p]).wrapping_add(delta);
                    if !(undefined && covered)
                        && oslot.jobs[p] != next_handed
                        && (ost_p == PartState::Gpu
                            || (ost_p == PartState::Cpu && oslot.snap[p] != 0)
                            || (ost.writable && ost_p == PartState::Both))
                    {
                        olds.push((osid, osi, p));
                    }
                }
            }
        }
        let mut marks = Vec::new();
        let mut out_olds = Vec::with_capacity(olds.len());
        if !checking {
            for &(osid, osi, p) in &olds {
                let st = self.stors[osid.0 as usize].as_mut().unwrap();
                st.slots[osi as usize].busy |= 1u8 << p;
                st.slots[osi as usize].h.bump();
                st.pins += 1;
            }
            for &(osid, _, _) in &olds { self.note_gpu_use(osid); }
            if let Some(st) = self.stor_mut(sid) { st.pins += 1; }
        }
        for &(osid, osi, p) in &olds {
            let (promote, pg) = {
                let sl = &self.stor(osid).unwrap().slots[osi as usize];
                (sl.state[p] == PartState::Cpu && sl.snap[p] != 0, sl.page)
            };
            if promote {
                self.promote_snap_to_merge(osid, osi, p, false);
                self.set_part_state(osid, osi as usize, p, PartState::Gpu);
                if let Some(st) = self.stor_mut(osid) { st.rb_poison = true; }
                self.want_mark(pg, p, &mut marks);
            }
            let sl = &self.stor(osid).unwrap().slots[osi as usize];
            out_olds.push(CohOldItem {
                stor_id: osid, slot_idx: osi, page: sl.page.unwrap_or(MEM_NONE), part: p as u8,
                lo: sl.span_lo[p], hi: sl.span_hi[p], has_merge: sl.merge[p] != 0 || sl.rawm & (1u8 << p) != 0,
            });
        }
        CurrentBeginResult::Ready { marks, olds: out_olds }
    }

    pub fn current_finish(&mut self, sid: StorId, start: PartState, olds: &[(StorId, u32, u8)]) -> (Vec<CohMark>, bool) {
        let mut marks = Vec::new();
        let (nslots, cur_writable, has_shared) = self.stor(sid)
            .map(|s| (s.slots.len(), s.writable, s.shared_page_slots > 0))
            .unwrap_or((0, false, false));
        let is_sl = self.stor(sid).is_some_and(|s| s.rep == Representation::SharedLinear);
        let skip_live_ro = !cur_writable && start == PartState::Cpu;
        for i in 0..nslots {
            let (removed, pg, holds_arr, state_arr) = match self.stor(sid) {
                Some(st) => (st.removed, st.slots[i].page, st.slots[i].holds, st.slots[i].state),
                None => break,
            };
            if removed { break; }
            let slot_shared = has_shared && pg.and_then(|p| self.by_page.get(&p)).is_some_and(|h| h.len() > 1);
            for p in 0..4usize {
                let (is_hold, was) = (holds_arr[p], state_arr[p]);
                let other = is_hold == PartState::Cpu && slot_shared
                    && self.shadow_overlaps(sid, i, p, pg.unwrap(), skip_live_ro);
                if is_sl {
                    // The texture is guest memory, and the older ones were exported to it first: readable, no job.
                    if was == PartState::Stale { self.set_part_state_why(sid, i, p, PartState::Both, 10); }
                } else if was == PartState::Stale || (other && was == PartState::Both && start == PartState::Cpu) {
                    self.set_part_state_why(sid, i, p, start, 10);
                    if start == PartState::Cpu { self.push_todo(sid, i as u32); }
                    if start == PartState::Gpu {
                        let count = self.count_undrawn;
                        if let Some(st) = self.stor_mut(sid) {
                            st.rb_poison = true;
                            if count { st.slots[i].begun |= 1u8 << p; }
                        }
                    }
                }
                if is_hold != PartState::None { self.want_mark(pg, p, &mut marks); }
            }
        }
        for &(osid, osi, p) in olds {
            if let Some(st) = self.stor_mut(osid) {
                if let Some(sl) = st.slots.get_mut(osi as usize) {
                    sl.busy &= !(1u8 << p);
                    sl.h.bump();
                }
                st.pins = st.pins.saturating_sub(1);
            }
        }
        if is_sl {
            if let Some(st) = self.stor_mut(sid) { st.sl_wr_all_ok = false; }
        }
        if let Some(st) = self.stor_mut(sid) {
            st.pins = st.pins.saturating_sub(1);
        }
        if start == PartState::Gpu && !is_sl { self.clear_gpu_lost_if_clean(sid, true); }
        (marks, !self.dead.is_empty())
    }

    fn readd_note_remove(&mut self, key: u64) {
        if self.readd_recent.insert(key) {
            self.readd_fifo.push_back(key);
            while self.readd_fifo.len() > READD_RECENT_CAP {
                if let Some(old) = self.readd_fifo.pop_front() { self.readd_recent.remove(&old); }
            }
        }
    }

    fn readd_note_add(&mut self, layout: &CohLayout, writable: bool) {
        if self.readd_recent.remove(&readd_key(layout)) {
            self.conv_readd[0] += 1;
            self.conv_readd[1] += layout.bytes;
            if !writable { self.conv_readd[2] += 1; }
        }
    }

    /// `[new storages with the exact layout of one removed shortly before, their bytes, how many read-only]`.
    pub fn conv_readd_stats(&self) -> [u64; 3] { self.conv_readd }

    pub fn unpin_stor(&mut self, sid: StorId) {
        if let Some(st) = self.stor_mut(sid) {
            st.pins = st.pins.saturating_sub(1);
        }
    }

    fn find_matching_stor(&self, layout: &CohLayout) -> Option<StorId> {
        let first_va = layout.va & !(MEM_PAGE - 1);
        self.by_va.get(&first_va)?.iter().find_map(|&(sid, _)| {
            self.stor(sid).filter(|st| !st.removed && st.layout.same(layout)).map(|_| sid)
        })
    }

    fn promote_writable_existing(&mut self, sid: StorId) {
        if self.stor(sid).is_none_or(|st| st.writable) { return; }
        let nslots = {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            st.writable = true;
            st.slots.len()
        };
        self.sync_demat_membership(sid);
        for i in 0..nslots { self.push_todo(sid, i as u32); }
    }

    pub fn join(&mut self, layout: &CohLayout, writable: bool) -> Result<(u32, StorId, u32, u32, bool), u32> {
        let Some(sid) = self.find_matching_stor(layout).filter(|&s| self.stor(s).is_some_and(|st| st.handle != 0)) else {
            return Err(2); // TEX_E_DESC
        };
        let Some(id) = self.alloc_tex_id() else { return Err(3) };
        if writable { self.promote_writable_existing(sid); }
        self.bump_announced(sid);
        let (handle, stencil, stale) = {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            st.tex_ids.push(id);
            let has_stale = st.n_stale > 0;
            if has_stale { st.pins += 1; }
            (st.handle, st.stencil, has_stale)
        };
        self.ids[id as usize] = IdEntry { stor: Some(sid), ..IdEntry::default() };
        self.alive += 1;
        self.counts.textures += 1;
        Ok((id, sid, handle, stencil, stale))
    }

    pub fn revive_prepare(&mut self, id: u32) -> Option<StorId> {
        // A tagged writable use is handled by `sync_one_mips` (gfx_queue.c revives every sync_tex entry).
        if id & SYNC_ONE_WRITABLE_USE != 0 { return None; }
        let sid = self.stor_of_tex(id)?;
        if self.stor(sid)?.removed { return None; }
        self.revive_gpu_lost(sid);
        self.bump_announced(sid);
        let st = self.stors[sid.0 as usize].as_mut()?;
        if st.n_stale > 0 { st.pins += 1; Some(sid) } else { None }
    }

    pub fn add(
        &mut self, layout: CohLayout, tex_all: Option<Box<CohTexAll>>,
        exec_handle: u32, exec_stencil: u32, writable: bool, slot_pages: &[u32],
    ) -> Result<(u32, StorId, bool), u32> {
        self.add_ex(layout, tex_all, exec_handle, exec_stencil, writable, slot_pages, false)
    }

    /// `add`; `shared_linear` makes a NEW storage SharedLinear. An existing one keeps its representation: the host sees
    /// `fresh == false` and drops its own texture.
    #[allow(clippy::too_many_arguments)]
    pub fn add_ex(
        &mut self, layout: CohLayout, tex_all: Option<Box<CohTexAll>>,
        exec_handle: u32, exec_stencil: u32, writable: bool, slot_pages: &[u32], shared_linear: bool,
    ) -> Result<(u32, StorId, bool), u32> {
        let Some(id) = self.alloc_tex_id() else { return Err(3) };
        let (sid, fresh) = if let Some(existing) = self.find_matching_stor(&layout) {
            if writable { self.promote_writable_existing(existing); }
            self.bump_announced(existing);
            (existing, false)
        } else {
            self.readd_note_add(&layout, writable);
            self.stor_seq = self.stor_seq.wrapping_add(1).max(1);
            let aseq = self.stor_seq;
            let sid = self.alloc_stor_id();
            let first_va = layout.va & !(MEM_PAGE - 1);
            let mut mapped_slots = 0u32;
            let slots: Vec<CohSlot> = slot_pages.iter().enumerate().map(|(i, &pg_raw)| {
                let pg = (pg_raw != MEM_NONE).then(|| { mapped_slots += 1; pg_raw });
                CohSlot::new(first_va + (i as u64) * MEM_PAGE, pg, &layout)
            }).collect();
            let nslots = slots.len();
            let use_clk = self.gpu_idle_clock;
            self.stors[sid.0 as usize] = Some(Stor {
                id: sid, layout, tex_all, tex_ids: Vec::new(), handle: 0, stencil: 0,
                mapped_slots, mapped_cpu: 0, n_cpu: 0, n_stale: 0, n_gpu: 0, n_both: 0,
                shared_page_slots: 0, queued: 0, pins: 0, left: 0, after: 0,
                write_gen: 0, writable, removed: false, told: false,
                last_wrote_src: 0, drawn_at: 0, drawn: Vec::new(), demat_queued: false, gpu_lost: false, idle_since_sweep: 0,
                announced_seq: aseq, rb_epoch: 0, rb_poison: false,
                rep: if shared_linear { Representation::SharedLinear } else { Representation::PrivateTwin },
                sl_detach_pending: false, sl_failed: false, sl_was: false, sl_old_readers: false,
                sl_gpu_use_gen: 0, sl_last_write_gpu_gen: 0, sl_kw_waits: 0, sl_wr_all_ok: false,
                sl_cpu_reads_gpu: false, sl_last_nbr_wait_gpu_gen: 0, sl_nbr_waits: 0,
                gpu_use_clock: use_clk, cpu_taken: false, cpu_taken_unsettled: false,
                slots,
            });
            if shared_linear { self.sl_stats[SL_STORS] += 1; }
            let mut seen_ov: FastSet<StorId> = FastSet::default();
            for i in 0..nslots {
                let (sva, pg, holds) = {
                    let sl = &self.stor(sid).unwrap().slots[i];
                    (sl.va, sl.page, sl.holds)
                };
                self.by_va.entry(sva).or_default().push((sid, i as u32));
                if let Some(p_no) = pg { self.by_page_insert(p_no, sid, i as u32); }
                for p in 0..4usize {
                    if holds[p] != PartState::None {
                        self.record_add_slot_overlap_stats(sid, i, p, pg, layout.va, &mut seen_ov);
                    }
                    let init = if holds[p] == PartState::Cpu { PartState::Stale } else { holds[p] };
                    self.set_part_state_why(sid, i, p, init, 1);
                }
            }
            self.counts.overlaps_other += seen_ov.len() as u64;
            (sid, true)
        };

        self.ids[id as usize] = IdEntry { stor: Some(sid), handle: exec_handle, stencil: exec_stencil };
        {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            if st.tex_ids.is_empty() {
                st.handle = exec_handle;
                st.stencil = exec_stencil;
            }
            st.tex_ids.push(id);
            st.pins += 1;
        }
        self.sync_demat_membership(sid);
        self.alive += 1;
        self.counts.textures += 1;
        Ok((id, sid, fresh))
    }

    pub fn activate_prepare(&mut self, id: u32) -> Option<(StorId, bool)> {
        let sid = self.stor_of_tex(id)?;
        // Activation is a GPU use.
        self.note_gpu_use(sid);
        let st = self.stor_mut(sid)?;
        st.idle_since_sweep = 0;
        st.sl_wr_all_ok = false;
        st.pins += 1;
        Some((sid, st.writable))
    }

    pub fn remove(&mut self, id: u32, after_ticket: u64) -> (Vec<CohMark>, Option<CohGone>, bool) {
        let mut marks = Vec::new();
        let mut immediate_gone = None;
        let Some(sid) = self.stor_of_tex(id) else { return (marks, None, !self.dead.is_empty()) };
        let was = self.ids[id as usize];
        self.ids[id as usize] = IdEntry::default();
        self.free_ids.push(id);
        self.alive = self.alive.saturating_sub(1);
        self.counts.textures = self.counts.textures.saturating_sub(1);

        let remaining_first = {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            st.tex_ids.retain(|&x| x != id);
            st.tex_ids.first().copied()
        };
        if let Some(first_rem) = remaining_first {
            let fe = self.ids[first_rem as usize];
            let swapped = {
                let st = self.stors[sid.0 as usize].as_mut().unwrap();
                if was.handle != 0 && was.handle == st.handle && fe.handle != 0 {
                    immediate_gone = Some(CohGone { handle: was.handle, stencil: was.stencil, after_ticket });
                    (st.handle, st.stencil) = (fe.handle, fe.stencil);
                    true
                } else {
                    if was.handle != 0 && was.handle != st.handle { immediate_gone = Some(CohGone { handle: was.handle, stencil: was.stencil, after_ticket }); }
                    false
                }
            };
            if swapped {
                if fe.handle != was.handle {
                    for i in 0..self.stor(sid).unwrap().slots.len() {
                        let (sa, pg) = { let sl = &self.stor(sid).unwrap().slots[i]; (sl.state, sl.page) };
                        let mut d = false;
                        for p in 0..4usize { if sa[p] == PartState::Both { self.set_part_state_why(sid, i, p, PartState::Cpu, 19); self.want_mark(pg, p, &mut marks); d = true; } }
                        if d { self.push_todo(sid, i as u32); }
                    }
                }
                self.sync_demat_membership(sid);
            }
        } else {
            let nslots = self.stor(sid).unwrap().slots.len();
            for i in 0..nslots {
                for p in 0..4usize {
                    let (st_p, pg) = { let sl = &self.stor(sid).unwrap().slots[i]; (sl.state[p], sl.page) };
                    if st_p == PartState::Gpu && pg.is_some() {
                        self.stors[sid.0 as usize].as_mut().unwrap().left += 1;
                        continue;
                    }
                    self.set_part_state(sid, i, p, PartState::None);
                    if matches!(st_p, PartState::Both | PartState::Meta | PartState::Gpu | PartState::Stale) {
                        self.want_mark(pg, p, &mut marks);
                    }
                }
            }
            let key = readd_key(&self.stor(sid).unwrap().layout);
            self.readd_note_remove(key);
            {
                let st = self.stors[sid.0 as usize].as_mut().unwrap();
                st.removed = true;
                st.after = after_ticket;
                st.idle_since_sweep = 0;
            }
            self.demat_cands.remove(&sid);
            self.dead.push(sid);
            self.sync_dirty.store(1, Ordering::SeqCst);
        }
        (marks, immediate_gone, !self.dead.is_empty())
    }

    pub fn retire(&mut self, va: u64, bytes: u64) -> (Vec<CohMark>, bool) {
        let mut marks = Vec::new();
        if bytes == 0 { return (marks, !self.dead.is_empty()); }
        let end = va.saturating_add(bytes);
        let mut at = va & !(MEM_PAGE - 1);
        while at < end {
            if let Some(list) = self.by_va.get(&at).map(|v| SmallHolders::from_slice(v)) {
                for &(sid, si) in list.as_slice() {
                    let Some((stor_va, pg)) = self.stor(sid).filter(|s| s.removed).map(|s| (s.layout.va, s.slots[si as usize].page)) else {
                        continue;
                    };
                    for p in 0..4usize {
                        let (st_p, lo, hi) = { let sl = &self.stor(sid).unwrap().slots[si as usize]; (sl.state[p], sl.span_lo[p], sl.span_hi[p]) };
                        if st_p == PartState::Gpu && stor_va.saturating_add(lo) < end && stor_va.saturating_add(hi) > va {
                            self.set_part_state(sid, si as usize, p, PartState::None);
                            self.want_mark(pg, p, &mut marks);
                        }
                    }
                }
            }
            match at.checked_add(MEM_PAGE) { Some(next) => at = next, None => break }
        }
        (marks, !self.dead.is_empty())
    }

    /// A raw GPU write to `[lo_off, hi_off)` of physical `page`: overlapped `Both` parts become `Cpu`. No `memMark`, so
    /// submit threads and the completion thread may call it. `epoch` is the exec arrival counter read after the writer
    /// was put: it orders later readbacks of these storages after the writer. 0: unknown, their readbacks then wait for
    /// everything.
    pub fn invalidate_raw_write_page_ep(&mut self, page: u32, lo_off: u64, hi_off: u64, epoch: u64) -> u32 {
        if lo_off >= hi_off || page == MEM_NONE { return 0; }
        let Some(holders) = self.by_page.get(&page).map(|v| SmallHolders::from_slice(v)) else { return 0 };
        // Storages that were retired, or not settled since, before this write. Taken first: the revive of one holder
        // below must not hide it from another slot of the same storage. The list is empty unless there are such
        // storages.
        let retired_before: Vec<StorId> = if self.cpu_taken_stors.is_empty() {
            Vec::new()
        } else {
            holders.as_slice().iter().map(|&(sid, _)| sid)
                .filter(|&sid| self.stor(sid).is_some_and(|st| st.cpu_taken || st.cpu_taken_unsettled)).collect()
        };
        let mut invalidated = 0u32;
        for &(sid, si) in holders.as_slice() {
            let raw_hit = self.stor(sid).is_some_and(|st| {
                let sl = &st.slots[si as usize];
                (0..4usize).any(|part| {
                    let p_lo = (part as u64) * PART_BYTES;
                    !(lo_off >= p_lo + PART_BYTES || hi_off <= p_lo) && sl.overlaps_in_page(st.layout.va, part, lo_off, hi_off)
                })
            });
            if raw_hit {
                let mut sl_hit = false;
                if let Some(st) = self.stor_mut(sid) {
                    if epoch == 0 { st.rb_poison = true; } else { st.rb_epoch = st.rb_epoch.max(epoch); }
                    if st.rep == Representation::SharedLinear {
                        st.sl_gpu_use_gen = st.sl_gpu_use_gen.wrapping_add(1).max(1);
                        st.sl_wr_all_ok = false;
                        sl_hit = true;
                    }
                }
                if sl_hit { self.sl_stats[SL_RAW_KEEP] += 1; }
                // A raw GPU write over its bytes is a GPU use.
                self.note_gpu_use(sid);
                if retired_before.contains(&sid) { self.cpu_taken_raw_unsnap(sid, si, lo_off, hi_off); }
            }
            let mut slot_dirty = false;
            for part in 0..4usize {
                let p_lo = (part as u64) * PART_BYTES;
                if lo_off >= p_lo + PART_BYTES || hi_off <= p_lo { continue; }
                if raw_hit {
                    if let Some(st) = self.stor_mut(sid) { st.slots[si as usize].aged &= !(1u8 << part); }
                }
                let hit = self.stor(sid).is_some_and(|st| {
                    let sl = &st.slots[si as usize];
                    // A raw GPU write over SharedLinear bytes lands in the texture itself: no upload is due and the
                    // state stays.
                    !st.removed && sl.state[part] == PartState::Both && st.rep != Representation::SharedLinear
                        && sl.part_va(part) < st.layout.va.saturating_add(st.layout.bytes)
                        && sl.overlaps_in_page(st.layout.va, part, lo_off, hi_off)
                });
                if hit {
                    if let Some(st) = self.stor_mut(sid) {
                        let sl = &mut st.slots[si as usize];
                        sl.marking &= !(1u8 << part);
                        sl.jobs[part] = 0;
                    }
                    self.set_part_state_why(sid, si as usize, part, PartState::Cpu, 18);
                    slot_dirty = true;
                    invalidated += 1;
                }
            }
            if slot_dirty {
                self.push_todo(sid, si);
            }
        }
        invalidated
    }

    // A command wrote [lo_off, hi_off) of `page` by address, at queue position `at`. A storage that claims a part there
    // (`Gpu`) loses the claim for exactly these bytes: they are kept in `raw_over`, every copy of the part back to
    // memory first takes them into the texture, and so does the next sync. A part they cover whole goes back to memory
    // at once. `later`: what the same list drew behind the write; that, and what a later list drew, stays the storage's.
    pub fn raw_wrote_page(&mut self, page: u32, lo_off: u64, hi_off: u64, epoch: u64, at: u64, later: &[CohWrote]) -> u32 {
        let mut n = self.invalidate_raw_write_page_ep(page, lo_off, hi_off, epoch);
        if lo_off >= hi_off || page == MEM_NONE { return n; }
        let Some(holders) = self.by_page.get(&page).map(|v| SmallHolders::from_slice(v)) else { return n };
        for &(sid, si) in holders.as_slice() {
            let Some(st) = self.stor(sid) else { continue };
            if st.n_gpu == 0 || st.rep == Representation::SharedLinear || st.drawn_at > at { continue; }
            let mut not: Vec<CohArea> = Vec::new();
            for a in later.iter().filter(|w| st.tex_ids.contains(&w.tex)).map(|w| area_norm(st, w.area))
                .chain(st.drawn.iter().filter(|d| d.1 > at).map(|d| d.0)) {
                if !not.contains(&a) { not.push(a); }
            }
            if not.contains(&CohArea::default()) { continue; }
            let (removed, va, step, sl) = (st.removed, st.layout.va, (st.layout.diff_step() as u64).max(1), st.slots[si as usize]);
            for p in 0..4usize {
                if sl.state[p] != PartState::Gpu || sl.span_lo[p] >= sl.span_hi[p] { continue; }
                // The page's first byte, counted from the storage's. A storage may begin inside the page.
                let base = sl.va.wrapping_sub(va) as i64;
                let (slo, shi) = (sl.span_lo[p] as i64, sl.span_hi[p] as i64);
                let (lo, hi) = ((base + lo_off as i64).max(slo), (base + hi_off as i64).min(shi));
                if lo >= hi { continue; }
                // An element is converted whole.
                let (lo, hi) = ((lo as u64 / step * step).max(slo as u64), (hi as u64).div_ceil(step).saturating_mul(step).min(shi as u64));
                n += 1;
                let bit = 1u8 << p;
                let v = self.raw_over.entry((sid, si, p as u8)).or_default();
                raw_add(v, RawOver { lo, hi, at, not: not.clone(), given: false, put_at: 0, handed: false });
                let whole = v.len() == 1 && v[0].not.is_empty() && v[0].lo == slo as u64 && v[0].hi == shi as u64;
                if let Some(st) = self.stor_mut(sid) { st.slots[si as usize].rawm |= bit; st.slots[si as usize].h.bump(); }
                if whole && !removed && (sl.busy | sl.marking | sl.gmerge) & bit == 0 && sl.merge[p] == 0 {
                    if let Some(st) = self.stor_mut(sid) { st.slots[si as usize].jobs[p] = 0; }
                    self.set_part_state_why(sid, si as usize, p, PartState::Cpu, 18);
                }
                self.push_todo(sid, si);
            }
        }
        n
    }

    /// Hands out what is to be uploaded for `raw_over` on this part. False: nothing.
    pub(super) fn raw_give(&mut self, sid: StorId, si: u32, part: usize) -> bool {
        if self.raw_over.is_empty() { return false; }
        let Some(v) = self.raw_over.get_mut(&(sid, si, part as u8)) else { return false };
        let mut new = false;
        for r in v.iter_mut() { r.given = true; new |= !r.handed; }
        new
    }

    /// The ranges to upload. Those the executor has are left out: whatever is ordered behind their upload finds them in the
    /// texture, and a draw that nobody has reported yet may lie between. `edit`: also those, for an export in front of a page
    /// edit, which may run before that upload has (then no such draw has run either).
    pub(super) fn raw_ranges(&self, sid: StorId, si: u32, part: usize, edit: bool) -> Vec<(u64, u64, Vec<CohArea>)> {
        if self.raw_over.is_empty() { return Vec::new(); }
        self.raw_over.get(&(sid, si, part as u8)).map_or(Vec::new(), |v| v.iter().filter(|r| edit || !r.handed).map(|r| (r.lo, r.hi, r.not.clone())).collect())
    }

    fn raw_keep(&mut self, sid: StorId, si: usize, part: usize, keep: impl Fn(&RawOver) -> bool) {
        if self.raw_over.is_empty() { return; }
        let k = (sid, si as u32, part as u8);
        let Some(v) = self.raw_over.get_mut(&k) else { return };
        v.retain(keep);
        if !v.is_empty() { return; }
        self.raw_over.remove(&k);
        if let Some(st) = self.stor_mut(sid) { st.slots[si].rawm &= !(1u8 << part); }
    }
    /// What was written at `upto` or before goes.
    fn raw_drop(&mut self, sid: StorId, si: usize, part: usize, upto: u64) { self.raw_keep(sid, si, part, |r| r.at > upto); }
    /// Ranges whose upload has run go. `now`: the arrival counter; `passed`: everything up to it has run.
    /// Returns how many parts still have ranges, or `owed` ones, which may become such.
    pub fn raw_tidy(&mut self, now: u64, passed: u64) -> u32 {
        let keys: Vec<(StorId, u32, u8)> = self.raw_over.keys().copied().collect();
        for k in keys {
            self.raw_keep(k.0, k.1 as usize, k.2 as usize, |r| r.put_at == 0 || r.put_at > passed);
            if let Some(v) = self.raw_over.get_mut(&k) {
                for r in v.iter_mut() { if r.handed && r.put_at == 0 { r.put_at = now.max(1); } }
            }
        }
        (self.raw_over.len() + self.owed.len()) as u32
    }
    /// Drawn at `upto`: `areas` (none: all of it) of what was written before is the storage's again.
    fn raw_drop_drawn(&mut self, sid: StorId, upto: u64, areas: &[CohArea]) {
        if self.raw_over.is_empty() { return; }
        let keys: Vec<(u32, u8)> = self.raw_over.keys().filter(|k| k.0 == sid).map(|k| (k.1, k.2)).collect();
        for (si, p) in keys {
            if areas.is_empty() { self.raw_drop(sid, si as usize, p as usize, upto); continue; }
            let Some(v) = self.raw_over.get_mut(&(sid, si, p)) else { continue };
            for r in v.iter_mut().filter(|r| r.at <= upto) {
                for a in areas { if !r.not.contains(a) { r.not.push(*a); } }
            }
        }
    }
    /// Notes the draw for writes that are told later. Returns its areas as the storage has them; none: the whole.
    fn note_drawn(st: &mut Stor, areas: &[CohArea], epoch: u64) -> Vec<CohArea> {
        let mut a: Vec<CohArea> = areas.iter().map(|&a| area_norm(st, a)).collect();
        if a.contains(&CohArea::default()) { a.clear(); }
        if epoch == 0 { return a; }
        if a.is_empty() {
            st.drawn_at = st.drawn_at.max(epoch);
            st.drawn.retain(|d| d.1 > epoch);
        }
        for &x in &a {
            if let Some(d) = st.drawn.iter_mut().find(|d| d.0 == x) { d.1 = d.1.max(epoch); continue; }
            if st.drawn.len() == DRAWN_AREAS {
                let k = (0..DRAWN_AREAS).min_by_key(|&k| st.drawn[k].1).unwrap();
                st.drawn_at = st.drawn_at.max(st.drawn.swap_remove(k).1);
            }
            st.drawn.push((x, epoch));
        }
        a
    }

    /// A GPU writer of texture `id` was put (tag 1: target, copy, clear and static writes, at submit) or ended (tag 3: its dirty UAV rows).
    /// `epoch` is the exec arrival counter read after the writing item was put (0: unknown; readbacks of the storage then wait for
    /// everything until no part is `Gpu`). Mapped `Both` and `Stale` parts become `Gpu`. Returns the marks to apply.
    ///
    /// A PrivateTwin part that is `Cpu` has newer bytes on both sides. It becomes `Gpu`, and its snapshot becomes a pending `merge`: the
    /// bytes the CPU changed since are uploaded before the twin is exported, so the guest ends up with both. Where both wrote the same
    /// byte the guest had a race, and the CPU's wins. Without a snapshot (the store covered the whole span of the part, or no bytes
    /// were available) it stays `Cpu`, counted in `PT_CPU_MARK_NOSNAP`.
    pub fn gpu_wrote_ep(&mut self, id: u32, tag: u8, epoch: u64) -> Vec<CohMark> { self.gpu_wrote_areas_ep(id, &[], tag, epoch) }

    /// `gpu_wrote_ep` for a writer that wrote only `areas` (none: the whole texture). The other levels and slices keep their
    /// state. Marked as well, a later CPU access would write the texture's old bytes back over what the game has put there since
    /// without telling anybody (a GPU store by address).
    pub fn gpu_wrote_areas_ep(&mut self, id: u32, areas: &[CohArea], tag: u8, epoch: u64) -> Vec<CohMark> {
        self.gpu_wrote_ended(id, areas, tag, epoch, u64::MAX).0
    }

    /// `gpu_wrote_areas_ep`, reported by `ticket`, which has ended (`u64::MAX`: not known). The report comes on another thread and may be late:
    /// a part that a later ticket has brought home since keeps its state, or the surface would claim again what is in guest memory.
    /// False: that goes for every part, and nothing has changed.
    pub fn gpu_wrote_ended(&mut self, id: u32, areas: &[CohArea], tag: u8, epoch: u64, ticket: u64) -> (Vec<CohMark>, bool) {
        let Some(sid) = self.stor_of_tex(id) else { return (Vec::new(), true) };
        let within = self.stor(sid).filter(|_| !areas.is_empty()).and_then(|st| super::tex_jobs::area_ranges(st, areas));
        if ticket != u64::MAX && self.stor(sid).is_some_and(|st| {
            let mut parts = st.slots.iter().flat_map(|sl| (0..4usize).map(move |p| (sl.span_lo[p], sl.span_hi[p], sl.home[p])))
                .filter(|&(lo, hi, _)| lo < hi && within.as_ref().is_none_or(|w| w.iter().any(|r| r.0 < hi && lo < r.1))).peekable();
            parts.peek().is_some() && parts.all(|(_, _, home)| ticket < home)
        }) { return (Vec::new(), false); }
        // A GPU write is a GPU use: a retired storage is revived first, then the mark treats its `Cpu` parts like any
        // others.
        self.note_gpu_use(sid);
        self.next_write_gen = self.next_write_gen.wrapping_add(1).max(1);
        let next_wgen = self.next_write_gen;
        let (nslots, n_both, n_stale, n_cpu, shared_slots, is_pt) = {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            st.idle_since_sweep = 0;
            if epoch == 0 { st.rb_poison = true; } else { st.rb_epoch = st.rb_epoch.max(epoch); }
            st.write_gen = next_wgen;
            if st.rep == Representation::SharedLinear {
                st.sl_gpu_use_gen = st.sl_gpu_use_gen.wrapping_add(1).max(1);
                st.sl_wr_all_ok = false;
            }
            (st.slots.len(), st.n_both, st.n_stale, st.mapped_cpu, st.shared_page_slots,
             st.rep == Representation::PrivateTwin && !st.removed)
        };
        let drawn = Self::note_drawn(self.stors[sid.0 as usize].as_mut().unwrap(), areas, if tag == 1 { epoch } else { 0 });
        self.raw_drop_drawn(sid, if epoch == 0 { u64::MAX } else { epoch }, &drawn);
        // Planted fault: a mark on a Cpu PrivateTwin part is dropped.
        #[cfg(test)]
        let cpu_fix = is_pt && self.neg_sl & 1024 == 0;
        #[cfg(not(test))]
        let cpu_fix = is_pt;
        let n_cpu = if cpu_fix { n_cpu } else { 0 };
        if n_both == 0 && n_stale == 0 && n_cpu == 0 && shared_slots == 0 && !self.count_undrawn {
            return (Vec::new(), true);
        }
        let mut at = 0usize;   // the first of `within` that does not end before the part: both run upwards
        let mut marks = Vec::new();
        let mut marked_any = false;
        for i in 0..nslots {
            let (pg, state_arr) = { let sl = &self.stor(sid).unwrap().slots[i]; (sl.page, sl.state) };
            let need_promote = state_arr.iter().any(|&s| matches!(s, PartState::Both | PartState::Stale)
                || (s == PartState::Cpu && n_cpu > 0 && pg.is_some()));
            let slot_shared = shared_slots > 0 && pg.and_then(|p| self.by_page.get(&p)).is_some_and(|h| h.len() > 1);
            if !need_promote && !slot_shared && !self.count_undrawn { continue; }
            for p in 0..4usize {
                let mut st_p = state_arr[p];
                if let Some(w) = &within {
                    let (lo, hi) = { let sl = &self.stor(sid).unwrap().slots[i]; (sl.span_lo[p], sl.span_hi[p]) };
                    while at < w.len() && w[at].1 <= lo { at += 1; }
                    if at == w.len() || hi <= w[at].0 {
                        if self.count_undrawn && is_pt && pg.is_some() && matches!(st_p, PartState::Both | PartState::Stale) {
                            self.stor_mut(sid).unwrap().slots[i].spared |= 1u8 << p;
                        }
                        continue;
                    }
                }
                if self.count_undrawn { self.stor_mut(sid).unwrap().slots[i].begun &= !(1u8 << p); }
                if ticket < self.stor(sid).unwrap().slots[i].home[p] { continue; }
                // Stores no sync has seen are newer than this work, whose submit had one: like a write by address over a
                // claimed part, the next sync takes them into the texture.
                let late = if st_p == PartState::Stale && pg.is_some() { self.owed_late(sid, i as u32, p) } else { Vec::new() };
                if st_p == PartState::Both || (st_p == PartState::Stale && pg.is_some()) {
                    if st_p == PartState::Stale && slot_shared && ticket != u64::MAX && epoch != 0 && hunt_open(HUNT_LATE_OVER) && self.hunt_newer(sid, i, p, pg.unwrap(), epoch) {
                        let st = self.stor(sid).unwrap();
                        hunt(HUNT_LATE_OVER, st.layout.va + st.slots[i].span_lo[p]);
                    }
                    self.clear_slot_snaps(sid, i, p, false);
                    if let Some(st) = self.stor_mut(sid) {
                        st.slots[i].jobs[p] = 0;
                        st.slots[i].sl_wr_ok &= !(1u8 << p);   // a pending writer: the part is protected again
                        st.slots[i].h.bump();
                    }
                    self.set_part_state_why(sid, i, p, PartState::Gpu, 14);
                    if !late.is_empty() {
                        let v = self.raw_over.entry((sid, i as u32, p as u8)).or_default();
                        for (lo, hi) in late { raw_add(v, RawOver { lo, hi, at: epoch, not: Vec::new(), given: false, put_at: 0, handed: false }); }
                        if let Some(st) = self.stor_mut(sid) { st.slots[i].rawm |= 1u8 << p; }
                        self.push_todo(sid, i as u32);
                    }
                    self.want_mark(pg, p, &mut marks);
                    marked_any = true;
                    st_p = PartState::Gpu;
                } else if st_p == PartState::Stale && pg.is_none() {
                    self.set_part_state_why(sid, i, p, PartState::Cpu, 14);
                    marked_any = true;
                } else if st_p == PartState::Cpu && pg.is_some() && n_cpu > 0 {
                    if self.cpu_part_take_gpu(sid, i, p) {
                        self.want_mark(pg, p, &mut marks);
                        marked_any = true;
                        st_p = PartState::Gpu;
                    }
                }
                if st_p == PartState::Gpu && slot_shared { self.shadow_overlaps(sid, i, p, pg.unwrap(), false); }
            }
        }
        if marked_any {
            if let Some(st) = self.stor_mut(sid) { st.last_wrote_src = tag; }
            // A texture that was freed and is drawn again has pixels again. What was not drawn stays `Stale`, as after a revive.
            if within.is_some() { self.revive_gpu_lost(sid); }
            self.clear_gpu_lost_if_clean(sid, false);
        }
        if self.stor(sid).is_some_and(|st| st.rep == Representation::SharedLinear) {
            self.sl_stats[SL_PENDING_MARKS] += 1;
            if self.sl_direct_read { self.sl_stats[SL_DIRECT_MARKS] += 1; }
        }
        (marks, true)
    }

    /// Counts the write-back of part `(sid, si, p)` as `kind` if nobody drew those bytes, once.
    pub(super) fn undrawn_look(&mut self, kind: usize, sid: StorId, si: usize, p: usize) {
        if !self.count_undrawn { return; }
        let Some(sl) = self.stor_mut(sid).map(|st| &mut st.slots[si]) else { return };
        let set = if kind == UNDRAWN_ACTIVATED { &mut sl.begun } else { &mut sl.spared };
        if *set >> p & 1 == 0 { return; }
        *set &= !(1u8 << p);
        let (lo, hi) = (sl.span_lo[p], sl.span_hi[p]);
        if lo < hi { self.undrawn_add(kind, sid, lo, hi - lo); }
    }

    pub(super) fn undrawn_add(&mut self, kind: usize, sid: StorId, lo: u64, bytes: u64) {
        if !self.count_undrawn { return; }
        self.undrawn.n[kind] += 1;
        self.undrawn.bytes[kind] += bytes;
        let at = self.undrawn.nnamed as usize;
        if at == UNDRAWN_NAMED { return; }
        let Some(st) = self.stor(sid) else { return };
        let page = (st.layout.va + lo) & !(PART_BYTES - 1);
        let levels = (0..st.layout.levels.min(15)).filter(|&k| super::tex_jobs::part_has_level(st, page, k)).fold(0, |m, k| m | 1u32 << k);
        let l = &st.layout;
        self.undrawn.named[at] = CohUndrawn {
            va: l.va + lo, bytes, frame: self.undrawn.frame, kind: kind as u32, handle: st.handle, levels,
            format: l.format, width: l.width, height: l.height,
        };
        self.undrawn.nnamed += 1;
    }

    /// A GPU command reads `[lo_off, hi_off)` of `page` by address: what the export would have written back undrawn, or does.
    pub fn undrawn_raw_read(&mut self, page: u32, lo_off: u64, hi_off: u64) {
        if !self.count_undrawn { return; }
        let Some(holders) = self.by_page.get(&page).map(|v| SmallHolders::from_slice(v)) else { return };
        for &(sid, si) in holders.as_slice() {
            for p in 0..4usize {
                if !self.stor(sid).is_some_and(|st| !st.removed && st.slots[si as usize].overlaps_in_page(st.layout.va, p, lo_off, hi_off)) { continue; }
                self.undrawn_look(UNDRAWN_RAW_READ, sid, si as usize, p);
                self.undrawn_look(UNDRAWN_ACTIVATED, sid, si as usize, p);
            }
        }
    }

    /// Frame `frame` begins; counting is on from the first call. What was counted so far.
    pub fn undrawn_frame(&mut self, frame: u64) -> Undrawn {
        self.count_undrawn = true;
        self.undrawn.frame = frame;
        self.undrawn
    }

    /// A GPU write mark on mapped PrivateTwin part `(sid, si, p)` that is `Cpu`. With a snapshot: it becomes the pending
    /// merge and the part `Gpu` (true). Without: stays `Cpu` (false).
    fn cpu_part_take_gpu(&mut self, sid: StorId, si: usize, p: usize) -> bool {
        let Some(st) = self.stor_mut(sid) else { return false };
        let sl = &mut st.slots[si];
        if sl.snap[p] == 0 {
            self.pt_counts[PT_CPU_MARK_NOSNAP] += 1;
            return false;
        }
        let mut old_m = std::mem::replace(&mut sl.merge[p], std::mem::replace(&mut sl.snap[p], 0));
        sl.marking &= !(1u8 << p);
        sl.jobs[p] = 0;
        sl.gmerge |= 1u8 << p;
        sl.merge_coal &= !(1u8 << p);   // a GPU merge stays exact
        sl.h.bump();
        self.snaps.drop_slot(&mut old_m);
        self.set_part_state_why(sid, si, p, PartState::Gpu, 14);
        self.push_todo(sid, si as u32);   // the next sync uploads the merge (settle_slot)
        self.pt_counts[PT_CPU_MARK_MERGED] += 1;
        true
    }

    /// A writer of texture `id` has completed (tag 3, from the ticket's own dirty UAV rows), so all it wrote is in
    /// memory. A SharedLinear storage then needs no export and no protection: only the write generation moves, the
    /// producer stamp stays, and aliases become `Stale`. False, and nothing done, for any other storage.
    /// A failed writer poisons the next readback and the next fault reports the failure.
    /// Without `sl_direct_read` the writer also settles the storage's `Gpu` parts back to `Both` (MEM_R marks in `marks`) if no newer write
    /// is pending (not poisoned, `rb_epoch <= epoch`). Otherwise only a fault would settle them, and every read would fault and wait. No
    /// bytes can be lost: completed writes of a SharedLinear storage are guest memory.
    pub fn gpu_wrote_done_sl_ex(&mut self, id: u32, epoch: u64, failed: bool, marks: &mut Vec<CohMark>) -> bool {
        let Some(sid) = self.stor_of_tex(id) else { return false };
        if self.stor(sid).is_none_or(|st| st.rep != Representation::SharedLinear || st.removed) { return false; }
        if failed {
            if let Some(st) = self.stor_mut(sid) { st.sl_failed = true; st.rb_poison = true; }
            self.sl_stats[SL_FAILED] += 1;
        }
        self.next_write_gen = self.next_write_gen.wrapping_add(1).max(1);
        let wgen = self.next_write_gen;
        let (nslots, shared_slots) = {
            let st = self.stors[sid.0 as usize].as_mut().unwrap();
            st.idle_since_sweep = 0;
            if epoch == 0 { st.rb_poison = true; } else { st.rb_epoch = st.rb_epoch.max(epoch); }
            st.write_gen = wgen;
            st.sl_gpu_use_gen = st.sl_gpu_use_gen.wrapping_add(1).max(1);
            st.sl_wr_all_ok = false;
            st.last_wrote_src = 3;
            (st.slots.len(), st.shared_page_slots)
        };
        if shared_slots > 0 {
            for i in 0..nslots {
                let (pg, holds) = { let sl = &self.stor(sid).unwrap().slots[i]; (sl.page, sl.holds) };
                let Some(pg) = pg else { continue };
                if self.by_page.get(&pg).is_none_or(|h| h.len() < 2) { continue; }
                for (p, &h) in holds.iter().enumerate() {
                    if h != PartState::None { self.shadow_overlaps(sid, i, p, pg, false); }
                }
            }
        }
        self.sl_stats[SL_DONE_MARKS] += 1;
        let settle = !self.sl_direct_read && !failed && epoch != 0
            && self.stor(sid).is_some_and(|st| st.n_gpu > 0 && !st.rb_poison && st.rb_epoch <= epoch);
        if settle {
            let mut parts: Vec<(usize, usize, Option<u32>)> = Vec::new();
            if let Some(st) = self.stor(sid) {
                for (i, sl) in st.slots.iter().enumerate() {
                    for p in 0..4usize {
                        if sl.state[p] == PartState::Gpu && sl.page.is_some() && ((sl.busy | sl.marking) >> p) & 1 == 0 {
                            parts.push((i, p, sl.page));
                        }
                    }
                }
            }
            for (i, p, pg) in parts {
                self.set_part_state_why(sid, i, p, PartState::Both, 8);
                self.want_mark(pg, p, marks);
                self.sl_stats[SL_DONE_SETTLED] += 1;
            }
        }
        true
    }

    /// A ticket whose items all arrived at or after `lo` (0 = unknown) FAILED or was recovered. A SharedLinear storage
    /// that it may have written through a target or a copy still has Gpu parts and a stamp at or above `lo`: it is marked
    /// `sl_failed` and poisoned. This may also hit storages of later writers; failures are rare, and that costs only a
    /// line in the log. Returns how many were flagged.
    pub fn sl_note_failed(&mut self, lo: u64) -> u32 {
        let (mut n, mut flipped) = (0u32, 0u32);
        for st in self.stors.iter_mut().flatten() {
            let sl = st.rep == Representation::SharedLinear;
            // SharedLinear: only writes not published yet (a SharedWait has reported the others). Flipped: a readback
            // may have published the failed bytes without a word, so report it in any case.
            if !(sl || st.sl_was) || st.removed || (sl && st.n_gpu == 0) { continue; }
            if lo != 0 && !st.rb_poison && st.rb_epoch < lo { continue; }
            st.rb_poison = true;
            // Readbacks of a flipped storage never report, so count it now.
            if sl { st.sl_failed = true; } else { flipped += 1; }
            n += 1;
        }
        if n > flipped { self.sl_stats[SL_FAILED] += 1; }
        if flipped != 0 { self.sl_stats[SL_FAILED] += u64::from(flipped); }
        n
    }

    /// Whether texture `id` is a SharedLinear storage under its own exec handle, not a second texture joined to one.
    pub fn is_shared_linear(&self, id: u32) -> bool {
        let h = self.ids.get(id as usize).map(|e| e.handle).unwrap_or(0);
        self.stor_of_tex(id).and_then(|sid| self.stor(sid))
            .is_some_and(|st| st.rep == Representation::SharedLinear && st.handle == h)
    }

    /// Return the marks and the storage's readback scope under the same lock.
    pub fn gpu_wrote_areas_ep_scope(&mut self, id: u32, areas: &[CohArea], tag: u8, epoch: u64) -> (Vec<CohMark>, u64, u32) {
        let marks = self.gpu_wrote_areas_ep(id, areas, tag, epoch);
        let (sc_ep, sc_flags) = match self.stor_of_tex(id).and_then(|sid| self.stor(sid).map(|st| (sid, st.write_gen))) {
            Some((sid, wg)) => { let (e, f, _) = self.readback_scope(&[(sid, wg)]); (e, f) }
            None => (0, RB_SCOPE_UNKNOWN),
        };
        (marks, sc_ep, sc_flags)
    }

    /// The `PT_*` counters.
    pub fn pt_stats(&self) -> [u64; PT_NSTATS] { self.pt_counts }

    /// Arms fence `fence_id` over the ranges `[va, va + pages * 64K)`: no NEW `current_begin()` or
    /// `touch_begin_page_ex()` (Readback, SharedWait) can take `slot.busy` there. True: no overlapping slot is busy now;
    /// the fence holds until `texMapped`. False: one is, and the fence stays armed, so no others join while it drains.
    pub fn map_fence_acquire(&mut self, fence_id: u64, ranges: &[(u64, u32)]) -> bool {
        if fence_id == 0 || ranges.is_empty() {
            return true;
        }
        self.map_fenced_vas.retain(|&(id, _, _)| id != fence_id);
        let mut total_pages: u64 = 0;
        let start_idx = self.map_fenced_vas.len();
        for &(va, pages) in ranges {
            if pages == 0 { continue; }
            let lo = va & !(MEM_PAGE - 1);
            let hi = lo.saturating_add((pages as u64).saturating_mul(MEM_PAGE));
            if hi > lo {
                self.map_fenced_vas.push((fence_id, lo, hi));
                total_pages = total_pages.saturating_add(pages as u64);
            }
        }
        if !self.map_fenced_vas.is_empty() {
            self.map_fence_active.store(1, Ordering::SeqCst);
        }
        if self.by_va.is_empty() || start_idx == self.map_fenced_vas.len() {
            return true;
        }
        let added = &self.map_fenced_vas[start_idx..];
        if total_pages <= self.by_va.len() as u64 {
            for &(_, lo, hi) in added {
                let mut at = lo;
                while at < hi {
                    if self.mapped_va_is_busy(at) {
                        return false;
                    }
                    match at.checked_add(MEM_PAGE) { Some(n) => at = n, None => break }
                }
            }
        } else {
            for (&sva, list) in &self.by_va {
                if added.iter().any(|&(_, lo, hi)| sva >= lo && sva < hi)
                    && list.iter().any(|&(sid, si)| self.stor(sid).is_some_and(|st| st.slots[si as usize].busy != 0))
                {
                    return false;
                }
            }
        }
        true
    }

    /// Clears fence `fence_id` (0: all). True if an entry was removed; the caller then wakes the `WaitTurn` waiters.
    pub fn map_fence_release(&mut self, fence_id: u64) -> bool {
        let before = self.map_fenced_vas.len();
        if fence_id == 0 {
            self.map_fenced_vas.clear();
        } else {
            self.map_fenced_vas.retain(|&(id, _, _)| id != fence_id);
        }
        if self.map_fenced_vas.is_empty() {
            self.map_fence_active.store(0, Ordering::SeqCst);
        }
        self.map_fenced_vas.len() != before
    }

    #[inline]
    pub fn map_fence_active(&self) -> bool {
        !self.map_fenced_vas.is_empty()
    }

    pub fn mapped_va_is_busy(&self, va: u64) -> bool {
        self.by_va.get(&va).is_some_and(|list| {
            list.iter().any(|&(sid, si)| self.stor(sid).is_some_and(|st| st.slots[si as usize].busy != 0))
        })
    }

    /// BEFORE a page edit maps `va` to `page_raw`: the export items of every live PrivateTwin's `Gpu` part at `va` whose
    /// page changes. Its twin has the newest bytes of the OLD page; without the export, mapping that page again later
    /// would read old bytes. The host encodes the jobs before the edit, while the GPU still sees the old page. No state
    /// changes here: the parts stay `Gpu` until `mapped_apply_page_with_skip`, and a CPU access meanwhile exports the same bytes
    /// again. SharedLinear storages need nothing, their texture is the old page. Removed storages are not exported
    /// (PT_REMAP_LOST), their handle may be gone.
    pub fn remap_export_items(&mut self, va: u64, page_raw: u32) -> Vec<CohTouchItem> {
        let new_page = (page_raw != MEM_NONE).then_some(page_raw);
        let mut out = Vec::new();
        let Some(list) = self.by_va.get(&va).map(|v| SmallHolders::from_slice(v)) else { return out };
        // Planted fault: no export before a remap.
        #[cfg(test)]
        if self.neg_sl & 2048 != 0 { return out; }
        let mut lost = 0u64;
        for &(sid, si) in list.as_slice() {
            let Some(st) = self.stor(sid) else { continue };
            let sl = &st.slots[si as usize];
            let Some(old) = sl.page else { continue };
            if Some(old) == new_page || st.rep != Representation::PrivateTwin { continue; }
            for p in 0..4usize {
                if sl.state[p] != PartState::Gpu || sl.span_lo[p] >= sl.span_hi[p] { continue; }
                if st.sl_detach_pending { continue; }   // its exec texture is still the shared one: the old page itself
                if st.removed || st.handle == 0 { lost += 1; continue; }
                out.push(CohTouchItem {
                    stor_id: sid, slot_idx: si, page: old, part: p as u8, stor_va: st.layout.va,
                    lo: sl.span_lo[p], hi: sl.span_hi[p], write_gen: st.write_gen, has_merge: sl.merge[p] != 0 || sl.rawm & (1u8 << p) != 0,
                });
            }
        }
        self.pt_counts[PT_REMAP_EXPORTS] += out.len() as u64;
        self.pt_counts[PT_REMAP_LOST] += lost;
        out
    }

    pub fn mapped_apply_page_with_skip<F>(
        &mut self, va: u64, page_raw: u32, has_demat: bool, mut skip_gpu_lost_remat: F,
        changes: &mut Vec<CohChange>, marks: &mut Vec<CohMark>, demat_cands: &mut Vec<StorId>,
    ) where
        F: FnMut(&[u32]) -> bool,
    {
        let new_page = (page_raw != MEM_NONE).then_some(page_raw);
        let Some(list) = self.by_va.get(&va).map(|v| SmallHolders::from_slice(v)) else { return };
        for &(sid, si) in list.as_slice().iter().rev() {
            let old_page = self.stor(sid).and_then(|s| s.slots[si as usize].page);
            // The SharedLinear texture views the OLD pages, so from here on it is not guest memory. Flip it before
            // anything below decides on jobs; they name the exec handle and come behind the host's swap in GPU order
            // (see `settle_slot`).
            #[cfg(test)]
            let keep_sl = self.neg_sl & 1 != 0;
            #[cfg(not(test))]
            let keep_sl = false;
            if old_page != new_page && !keep_sl && self.stor(sid).is_some_and(|st| st.rep == Representation::SharedLinear) {
                self.sl_flip_private(sid);
                // Its Gpu parts lose MEM_R with the marks of this call.
                let _ = self.sl_take_revokes(marks);
            }
            self.page_out(sid, si);
            self.page_in(sid, si, new_page);
            let mut mapped_changed = false;
            if let Some(st) = self.stor_mut(sid) {
                let n_cpu_slot = st.slots[si as usize].state.iter().filter(|&&s| s == PartState::Cpu).count() as u32;
                if old_page.is_none() && new_page.is_some() {
                    st.mapped_slots += 1;
                    st.mapped_cpu += n_cpu_slot;
                    mapped_changed = true;
                } else if old_page.is_some() && new_page.is_none() {
                    st.mapped_slots = st.mapped_slots.saturating_sub(1);
                    st.mapped_cpu = st.mapped_cpu.saturating_sub(n_cpu_slot);
                    mapped_changed = true;
                }
            }
            if mapped_changed { self.sync_demat_membership(sid); }
            let mut rowless_cached: Option<bool> = None;
            let mut check_rowless = |st: &Stor| -> bool {
                *rowless_cached.get_or_insert_with(|| skip_gpu_lost_remat(&st.tex_ids))
            };
            let defer_zombie_remat = new_page.is_some()
                && self.stor(sid).is_some_and(|st| !st.removed && st.gpu_lost && check_rowless(st));
            if old_page != new_page {
                for p in 0..4usize {
                    let (st_p, hold_p, removed) = {
                        let st = self.stor(sid).unwrap();
                        (st.slots[si as usize].state[p], st.slots[si as usize].holds[p], st.removed)
                    };
                    if st_p == PartState::None { continue; }
                    self.want_mark(old_page, p, marks);
                    self.clear_slot_snaps(sid, si as usize, p, true);
                    self.owed_drop(sid, si as usize, p, false);   // bytes of the old page
                    if let Some(st) = self.stor_mut(sid) { st.slots[si as usize].aged &= !(1u8 << p); }
                    if removed {
                        self.set_part_state_why(sid, si as usize, p, PartState::None, 12);
                    } else if defer_zombie_remat && hold_p == PartState::Cpu {
                        self.set_part_state_why(sid, si as usize, p, PartState::Stale, 12);
                    } else if matches!(st_p, PartState::Both | PartState::Gpu)
                        || (st_p == PartState::Stale && new_page.is_some() && !self.newer_alias(sid, si as usize, p))
                    {
                        self.set_part_state_why(sid, si as usize, p, PartState::Cpu, 12);
                    }
                    let new_st = self.stor(sid).unwrap().slots[si as usize].state[p];
                    if new_st == PartState::Meta || (new_st == PartState::Stale && !removed) {
                        self.want_mark(new_page, p, marks);
                    }
                }
            }
            if new_page.is_some() {
                if !defer_zombie_remat {
                    self.settle_slot(sid, si, SettleWhen::Map, 0, changes, marks);
                }
            } else if old_page.is_some() && has_demat {
                self.maybe_queue_unmap_demat(sid, demat_cands);
            }
        }
    }
}
