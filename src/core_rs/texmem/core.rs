//! texmem core: who owns the Metal copies of guest textures, when a copy is out of date, and when it gives its storage back.
//!
//! The whole design is two facts and one question.
//!   * A 16 KiB part of a physical page has a VERSION. Every write that could change its bytes moves the version on.
//!   * A copy remembers, for each of its parts, the page and the version it was made from. It is up to date when both are
//!     still the current ones. There is no other state, so no event can leave a copy in a wrong state.
//!   * A copy is NAMED while a descriptor in some heap, or work being submitted, can reach it. Only named copies are
//!     converted into. A copy nothing names, and no queued work can still use, gives its storage back.
//!
//! Rules (tests/texmem checks them):
//!   R1  A named, mapped, wanted part is up to date before the work that can sample it is submitted.
//!   R2  Nothing is converted into a copy that is not named. One exception: a page edit is executed late, in GPU order, and
//!       work queued behind it may use a copy whose descriptor is gone by then. So an edit also converts copies that work
//!       still in the queue may use.
//!   R3  A copy that two complete scans in a row did not find, and that nobody named meanwhile, is offered for release once
//!       all work queued up to the first of the two has been executed. The same holds for single mips of a copy that is still
//!       in use, except for a part that also holds bytes of a mip in use.
//!   R4  While any copy is up to date on a part, the part is ARMED: write-protected, so a write is seen.
//!   R5  A copy that comes back is compared part by part like any other. Release loses no information.
//!   R6  A new page under a copy voids that part, even if the old page comes back later: a conversion that was planned
//!       before the change may run after it and read the new page.
//!   R7  A shader store through a descriptor is known by address only when its work has ended. So work that may store is
//!       submitted with conversions behind its stores (`may_store`), and work submitted before the stores are reported with
//!       conversions at its start (`catch_up`): for every named copy that shares bytes with what may be written. The GPU
//!       runs those whose source was written. `stored` then moves the versions, and these copies move with them. The game does
//!       not use this; the random tests queue all their GPU writes this way.
//!
//! No timers, byte quotas, or memory thresholds. No Metal, no tiling, no callbacks: the caller takes a `Plan`, applies its
//! `arm` list, then its `exports` (and says `exported`), then its `ranges` (and says `handed`). The caller serialises plan /
//! take_free / freed / take_mips with one lock held until the plan's marks are applied. `wrote`, `map` and `name` may come from any
//! thread in between (each call is one short lock hold).

#[path = "levels.rs"] pub mod levels;
use levels::{Frame, Levels, Span, Sums};
use std::collections::{HashMap, HashSet, VecDeque};
use std::hash::{BuildHasherDefault, Hasher};

pub const GRANULE: u64 = 64 << 10;
pub const PART: u64 = 16 << 10;
pub const PARTS: usize = 4;
pub const NO_PAGE: u32 = u32::MAX;
/// Physical pages are numbered below this (MEM_PHYS_PAGES of mem.h). `pages` grows to the highest number seen, so a wrong one could
/// ask for hundreds of GB: `check_page` ends the program with a message instead.
pub const PAGES_MAX: u32 = 1 << 22;
fn check_page(p: u32) { assert!(p < PAGES_MAX, "[RED] texmem: physical page {p} is not below {PAGES_MAX}"); }
/// How many parts of removed textures are remembered to count `refilled` (16 bytes each). The oldest texture falls out first.
pub const ENDED_PARTS: usize = 1 << 20;
/// Scans that must miss a copy before it is offered for release (R3).
pub const MISSES_TO_RELEASE: u8 = 2;

/// What the core needs to know about a texture's memory. `part_mips[i]` = the mips with bytes in the i-th 16 KiB part,
/// counted from the granule that holds `va` (bit k = mip k; 0 = none of its bytes, or only bytes no mip uses).
#[derive(Clone, Debug)]
pub struct Shape {
    pub va: u64,
    pub bytes: u64,
    pub part_mips: Box<[u16]>,
}

impl Shape {
    pub fn first_granule(va: u64) -> u64 { va / GRANULE }
    pub fn granules(va: u64, bytes: u64) -> usize { ((va + bytes - 1) / GRANULE - va / GRANULE + 1) as usize }
    /// Part mask of byte ranges per mip: `mips` = (offset, bytes, mip).
    pub fn new(va: u64, bytes: u64, mips: impl IntoIterator<Item = (u64, u64, u32)>) -> Shape {
        assert!(bytes > 0);
        let base = va / GRANULE * GRANULE;
        let mut part_mips = vec![0u16; Self::granules(va, bytes) * PARTS].into_boxed_slice();
        for (off, len, mip) in mips {
            if len == 0 { continue; }
            let (lo, hi) = (va + off - base, va + (off + len).min(bytes) - base);
            for p in lo / PART..=(hi - 1) / PART { part_mips[p as usize] |= 1 << mip.min(15); }
        }
        Shape { va, bytes, part_mips }
    }
    /// Texture-relative bytes [lo, hi) of part `i`.
    fn span(&self, i: usize) -> (u64, u64) {
        let base = self.va / GRANULE * GRANULE + i as u64 * PART;
        (base.max(self.va) - self.va, (base + PART).min(self.va + self.bytes) - self.va)
    }
    /// The same, counted from the part's first byte.
    fn inside(&self, i: usize) -> (u64, u64) {
        let (lo, hi) = self.span(i);
        let at = (self.va + lo) % PART;
        (at, at + hi - lo)
    }
}

/// Who changed guest bytes.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Writer {
    /// The CPU, after which the part is writable without a fault: it is no longer armed.
    Cpu,
    /// One store carried out on the CPU's behalf; the part stays protected.
    ByHand,
    /// A GPU write by address.
    Raw,
    /// A GPU write into a surface the old code owns. The newest bytes are in that surface, not in guest memory.
    Surface,
    /// A GPU write that was reported before, now that the queue has passed it. Copies are out of date; who has the newest bytes was
    /// settled by the first report and the writes since.
    Again,
}

/// The source of a copy's part: the physical page and its version when the copy was made.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
struct Made { page: u32, ver: u64 }
/// The copy has bytes of a page the part had before, or of this one before a write that is still to come.
const OLD: Made = Made { page: NO_PAGE, ver: 1 };
/// A queued edit brings a page here that work queued behind it writes: convert at the queue's end, whatever the page is now.
const AHEAD: Made = Made { page: NO_PAGE, ver: 2 };
/// The copy has nothing there.
const NEVER: Made = Made { page: NO_PAGE, ver: 0 };
/// In `ver`: the copy had these bytes, but the storage of the part was given back. Kept to count refills (R5).
const GONE: u64 = 1 << 63;
impl Made {
    fn gone(self) -> bool { self.ver & GONE != 0 }
    /// There is storage behind the part, if the copy has any.
    fn held(self) -> bool { self != NEVER && !self.gone() }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum Held { Nothing, Storage }

/// How a stretch of `Stats::left_row` ended.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum RowEnd { Filled, Unnamed, Removed }
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct RowEnded { pub id: u32, pub handle: u32, pub frames: u64, pub never: bool, pub how: RowEnd }
/// The same of a stretch of `Stats::left_long`: from frame `from`, `frames` long.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct LeftEnded { pub id: u32, pub va: u64, pub bytes: u64, pub from: u64, pub frames: u64, pub how: RowEnd }
/// So many of them are named, no more.
const ROWS_TOLD: u64 = 256;

struct Rec<K> {
    id: u32,
    kind: K,
    shape: Shape,
    handle: u32,
    maps: Box<[u32]>,
    /// How often maps[g] changed. Only for the stamp of a claim.
    edits: Box<[u32]>,
    made: Box<[Made]>,
    held: Held,
    /// Some part may differ from its source. False is a promise; true is only a hint.
    stale: bool,
    queued: bool,
    /// Parts were left alone because a surface of the old code owns their bytes; the next naming takes them.
    owned_left: bool,
    /// The frame in which `owned_left` began, 0 = it is not; `left_told`: `left_longer` has named it. Counted only.
    left_at: u64,
    left_told: bool,
    /// Parts in `Core::left`, their mips, whether one of them never had any bytes here, and since which 3D frame (+ 1) something names
    /// them; 0 = nothing does. Counted only. `ran`: conversions of a part that were planned for this storage and not left out; 0 takes back `put`.
    left_parts: u32,
    left_mips: u16,
    left_never: bool,
    left_from: u64,
    ran: Option<Box<[u8]>>,
    /// A surface of the same description was made at its address after it (see `same_surface`).
    same_surface: bool,
    /// Named again since the last plan: it may take bytes from a surface.
    fresh_name: bool,
    /// Storage was given back and nobody has named the copy since.
    released: bool,
    /// What the host still has in hand for it: ranges of plans not `handed` yet, and holds. Its storage stays meanwhile.
    busy: u32,
    /// Holds, and the mips they reach: to a scan these are like a descriptor it found.
    holds: u32,
    hold_mips: u16,
    missed: u8,
    /// Mips named while page edits were pending, with the number of edits announced by then: all work that uses these mips is
    /// behind those edits.
    since: Vec<(u16, u64)>,
    /// The host's queue position after the last scan of the first two in a row that missed it: work queued before may use it.
    gone_at: u64,
    since_scan: u64,
    named_scan: u32,
    named_mips: u16,
    seen_scan: u32,
    seen_mips: u16,
    want: u16,
    /// Mips the last scan missed first, and the host's queue position then: work queued before may use them.
    old_want: u16,
    old_at: u64,
    /// Mips two scans missed, with the position at the second: their storage goes back. Mips that went out of use at different
    /// times keep their own positions, or the older ones would wait for work that cannot use them.
    idle: Vec<(u16, u64)>,
    /// Mips whose storage was given back and that nobody has named since.
    lost: u16,
    /// The host can only give the storage back as a whole.
    whole: bool,
    /// The host's texture starts at `first_mip`: only wanted mips are converted.
    by_level: bool,
    /// by_level: the mips that are converted. What an up to date part has of another mip was left out, so that mip is not there.
    got: u16,
    /// by_level: for each part, the mips that a conversion has been planned for since the storage was made, or since the mip came into
    /// use again. What changed later counts too: this says that something is there, not that it is the newest.
    put: Box<[u16]>,
    /// What a removed texture of this kind at this address was made from. For the count `refilled` alone: nothing else may
    /// read it. A part that is converted again is taken out.
    before: Option<Box<[Made]>>,
}
impl<K> Rec<K> {
    /// It is up to date again, or nothing names it any more.
    fn left_ends(&mut self, frame: u64, how: RowEnd, stats: &mut Stats, ended: &mut Vec<LeftEnded>) {
        let from = std::mem::take(&mut self.left_at);
        let n = frame.saturating_sub(from);
        if n > 1 && n < frame {
            stats.left_long[usize::from(self.same_surface)] += 1;
            stats.left_frames[usize::from(self.same_surface)] += n;
            if stats.left_long.iter().sum::<u64>() <= ROWS_TOLD { ended.push(LeftEnded { id: self.id, va: self.shape.va, bytes: self.shape.bytes, from, frames: n, how }); }
        }
        self.left_told = false;
    }
    /// Something names mips it was left without, from now on.
    fn row_begins(&mut self, mips: u16, frame3d: u64) {
        if self.left_parts != 0 && self.left_from == 0 && mips & self.left_mips != 0 { self.left_from = frame3d + 1; }
    }
    /// They are planned again, or nothing names them any more.
    fn row_ends(&mut self, frame3d: u64, how: RowEnd, stats: &mut Stats, ended: &mut Vec<RowEnded>) {
        if self.left_from == 0 { return; }
        let n = (frame3d + 1).saturating_sub(std::mem::take(&mut self.left_from));
        if n == 0 { stats.left_row_same += u64::from(how == RowEnd::Filled); return; }
        self.row_count(n, stats);
        if stats.left_row.iter().flatten().sum::<u64>() <= ROWS_TOLD { ended.push(RowEnded { id: self.id, handle: self.handle, frames: n, never: self.left_never, how }); }
    }
    fn row_count(&self, n: u64, stats: &mut Stats) {
        stats.left_row[usize::from(self.by_level)][usize::from(self.left_never)] += 1;
        stats.left_row_frames[usize::from(self.by_level)][usize::from(self.left_never)] += n;
        stats.left_row_max = stats.left_row_max.max(n);
    }
    fn live(&self) -> bool { self.missed == 0 }
    fn job_mips(&self) -> u16 { if self.by_level { self.got } else { !0 } }
    fn in_use(&self) -> u16 { if self.live() { self.want } else { 0 } }
    /// It is named again. If scans missed it, what it was wanted for before is as old as they say, and not wanted now.
    fn back(&mut self) {
        if self.missed == 0 { return; }
        let was = std::mem::take(&mut self.want);
        if self.missed >= MISSES_TO_RELEASE { self.add_idle(was, self.gone_at); } else { self.old_want = was; self.old_at = self.gone_at; }
        self.missed = 0;
    }
    fn add_idle(&mut self, mips: u16, at: u64) {
        self.not_idle(mips);
        if mips != 0 { self.idle.push((mips, at)); }
    }
    fn not_idle(&mut self, mips: u16) { self.idle.retain_mut(|x| { x.0 &= !mips; x.0 != 0 }); }
    /// The queue position after the last work that may use the part; u64::MAX while it is in use.
    fn last_use(&self, part: usize) -> u64 {
        let mips = self.shape.part_mips[part];
        if mips & self.hold_mips != 0 || self.live() && mips & self.want != 0 { return u64::MAX; }
        [(self.want, self.gone_at), (self.old_want, self.old_at)].iter().chain(&self.idle).filter(|x| mips & x.0 != 0).map(|x| x.1).max().unwrap_or(0)
    }
    /// `mips` come into use behind `edits` page edits. 0: nobody knows.
    fn used_since(&mut self, mips: u16, edits: u64) {
        self.since.retain_mut(|x| { x.0 &= !mips; x.0 != 0 });
        if mips != 0 && edits != 0 { self.since.push((mips, edits)); }
    }
    /// The number of edits that all work using one of `mips` is behind.
    fn edits_before(&self, mips: u16) -> u64 {
        let known = self.since.iter().fold(0, |m, x| m | x.0);
        if mips & !known != 0 { return 0; }
        self.since.iter().filter(|x| x.0 & mips != 0).map(|x| x.1).min().unwrap_or(0)
    }
    /// Mips out of use that work behind queue position `executed` may still sample.
    fn in_queue(&self, executed: u64) -> u16 {
        let old = if self.old_at > executed { self.old_want } else { 0 };
        self.idle.iter().filter(|x| x.1 > executed).fold(old, |m, x| m | x.0)
    }
}

#[derive(Clone, Default)]
struct PageState {
    ver: [u64; PARTS],
    /// The version of the last change that was not a surface's: guest memory is newer than a copy made before it.
    guest: [u64; PARTS],
    armed: u8,
    /// Parts whose newest bytes are in a surface of the old code.
    owned: u8,
    /// Of such a part the bytes that are, a bit for each 256; None = all of every part in `owned`. A small texture can share its
    /// part with a surface without sharing a byte with it.
    owned_bytes: Option<Box<[u64; PARTS]>>,
    /// The queue position after the last GPU write reported on it.
    gpu_at: u64,
    users: Vec<(u32, u32)>,   // (record slot, granule of the record)
}
/// The bits of `PageState::owned_bytes` for bytes [lo, hi) of a part.
fn owned_bits(lo: u64, hi: u64) -> u64 { (lo / 256..hi.div_ceil(256)).fold(0, |m, b| m | 1 << b) }
impl PageState {
    /// A surface got new pixels for bytes [lo, hi) of the page, in `parts`.
    fn own(&mut self, parts: u8, lo: u64, hi: u64) {
        let bits = |p: usize| {
            let at = p as u64 * PART;
            if hi <= at || lo >= at + PART { 0 } else { owned_bits(lo.max(at) - at, hi.min(at + PART) - at) }
        };
        let was = self.owned;
        self.owned |= parts;
        if self.owned_bytes.is_none() && (0..PARTS).all(|p| parts >> p & 1 == 0 || was >> p & 1 != 0 || bits(p) == !0) { return; }
        let own = self.owned_bytes.get_or_insert_with(|| Box::new([!0; PARTS]));
        for p in (0..PARTS).filter(|p| parts >> p & 1 != 0) { own[p] = bits(p) | if was >> p & 1 != 0 { own[p] } else { 0 }; }
        if own.iter().all(|b| *b == !0) { self.owned_bytes = None; }
    }
    /// The parts are nobody's any more.
    fn disown(&mut self, parts: u8) {
        self.owned &= !parts;
        if self.owned == 0 { self.owned_bytes = None; }
    }
    /// Does a surface have newer bytes for bytes [lo, hi) of part `p`?
    fn owns(&self, p: usize, (lo, hi): (u64, u64)) -> bool {
        self.owned >> p & 1 != 0 && self.owned_bytes.as_ref().is_none_or(|b| b[p] & owned_bits(lo, hi) != 0)
    }
}
fn drop_user(users: &mut Vec<(u32, u32)>, key: (u32, u32)) {
    if let Some(i) = users.iter().position(|x| *x == key) { users.swap_remove(i); }
    if users.is_empty() { *users = Vec::new(); }
}

/// Texture-relative bytes to convert.
/// `mips`: only these are converted. A part can hold bytes of others too; for a texture that is not `by_level` that is all of them.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Range { pub id: u32, pub handle: u32, pub va: u64, pub lo: u64, pub hi: u64, pub mips: u16 }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Arm { pub page: u32, pub parts: u8 }

/// Guest bytes [va, va + bytes), one whole part, that must first come back from the old code's surfaces. Two plans may ask for
/// the same part: it counts as back only when the host has said `exported`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Export { pub va: u64, pub bytes: u64, page: u32, part: u8, ver: u64 }

/// Apply in this order: `arm`, `exports`, `ranges`.
#[derive(Clone, Debug, Default)]
pub struct Plan {
    pub arm: Vec<Arm>,
    pub exports: Vec<Export>,
    pub ranges: Vec<Range>,
    pub bytes: u64,
    /// This is for a page edit, at its place in the queue, and every work item up to this position has been executed. Exports
    /// cannot run there: parts that need one are left for the next naming. None: the plan goes to the queue's end.
    pub edit: Option<u64>,
}
impl Plan {
    pub fn clear(&mut self) { self.arm.clear(); self.exports.clear(); self.ranges.clear(); self.bytes = 0; self.edit = None; }
    pub fn is_empty(&self) -> bool { self.arm.is_empty() && self.exports.is_empty() && self.ranges.is_empty() }
}

/// A part of a copy that equals guest memory: texture-relative bytes, the page and version it was made from.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Claim { pub va: u64, pub lo: u64, pub hi: u64, pub page: u32, pub part: u32, pub index: u32, pub ver: u64 }

/// Guest bytes [va, va + bytes) that work about to be submitted may store to through a descriptor. `tag`: the host's name.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct MayStore { pub va: u64, pub bytes: u64, pub tag: u32 }

/// Convert `range` if the work of `token` stored to `tag`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Behind { pub range: Range, pub token: u64, pub tag: u32 }

/// Submitted work whose stores are not reported yet.
struct Open {
    /// The bytes behind each entry of `tags`: an edit announced later may still come before the stores.
    spans: Vec<(u64, u64)>,
    token: u64,
    /// Page edits announced so far are before the stores, later ones behind them if they run in order (those convert by
    /// themselves).
    edits: u64,
    /// Per tag the pages (and parts) it lands on.
    tags: Vec<(u32, Vec<(u32, u8)>)>,
    /// (tag, id, part): these copies are converted behind the stores.
    covered: HashSet<(u32, u32, u32), BuildHasherDefault<IdHasher>>,
    /// (id, granule of the copy) that got its page from an edit that is surely behind the stores: what was converted since has them.
    moved: HashSet<(u32, u32), BuildHasherDefault<IdHasher>>,
    /// (id, granule) that got another page by an edit whose place is not fixed: what is there may be older than the stores.
    unsure: HashSet<(u32, u32), BuildHasherDefault<IdHasher>>,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Free { pub id: u32, pub handle: u32 }

/// Totals since the start, but `records`, `holding`, `late` and `behind`, which are now.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct Stats {
    pub records: u64,
    pub holding: u64,
    /// Guest bytes converted.
    pub converted: u64,
    /// ... of them, bytes a released copy already had, from the same page at the same version.
    pub refilled: u64,
    /// Bytes of removed textures that are not remembered any more: if they come back, `refilled` misses them.
    pub forgotten: u64,
    /// ... and bytes converted into a copy the next scan did not find any more.
    pub wasted: u64,
    pub releases: u64,
    /// Guest bytes of single mips whose storage was given back while the rest of the copy stayed.
    pub trimmed: u64,
    /// Copies or mips a scan found in a heap after their storage was given back, with nobody naming them first. Must stay 0.
    pub bad_use: u64,
    /// Copies the last plan left out of date for lack of budget.
    pub late: u64,
    /// Named copies left out of date because a surface of the old code has newer bytes (see `owned_left`).
    pub behind: u64,
    /// How often a named copy stayed `behind` for more than one frame, and the frames of it; [1]: a surface of the same
    /// description was made at its address, [0]: any other.
    pub left_long: [u64; 2],
    pub left_frames: [u64; 2],
    /// Parts whose conversion the host left out because their page was gone (see `left_out`): of textures named then; that this
    /// owner still took for converted (0, or a texture shows them as they are); converted since.
    pub left_out_named: u64,
    pub left_out_wrong: u64,
    pub left_out_made: u64,
    /// Those not converted since: without a page still; with one, wanted, and not in line for it (0, as above).
    pub left_out_gone: u64,
    pub left_out_owed: u64,
    /// Of the textures in `left_out`: how long one was named with such a part, until that part was planned again or nothing named it
    /// any more. [by_level][1: nothing was ever converted there in this storage]: textures for which a 3D frame ended meanwhile, and
    /// the 3D frames; the longest; those filled within the same 3D frame; those still open.
    pub left_row: [[u64; 2]; 2],
    pub left_row_frames: [[u64; 2]; 2],
    pub left_row_max: u64,
    pub left_row_same: u64,
    pub left_row_open: u64,
    /// The most textures any page has had at once.
    pub crowd: u64,
    /// Guest bytes converted although the newest queued edit unmaps them: work may overtake that edit.
    pub before_unmap: u64,
    pub scans: u64,
}

#[derive(Default)]
pub struct IdHasher(u64);
impl Hasher for IdHasher {
    fn finish(&self) -> u64 { self.0 }
    fn write(&mut self, b: &[u8]) { for &x in b { self.0 = (self.0 ^ u64::from(x)).wrapping_mul(0x100_0000_01b3); } }
    fn write_u32(&mut self, x: u32) { self.write_u64(u64::from(x)) }
    fn write_u64(&mut self, x: u64) { self.0 = (self.0 ^ x).wrapping_mul(0x9e37_79b9_7f4a_7c15).rotate_left(26); }
}
type FastMap<A, B> = HashMap<A, B, BuildHasherDefault<IdHasher>>;
/// Page edits that are announced and not applied: granule -> (page, number of the edit, queued in order), oldest first.
type Edits = FastMap<u64, Vec<(u32, u64, bool)>>;
/// An edit that unmaps granule `g` is queued.
fn unmap_queued(edits: &Edits, g: u64) -> bool {
    !edits.is_empty() && edits.get(&g).is_some_and(|l| l.iter().any(|x| x.0 == NO_PAGE))
}
/// A conversion must not go on into granule `g`: the host leaves one out when its pages are gone, but only as a whole. So
/// where an unmap is queued, each 64 KiB page has its own.
fn cut_at(edits: &Edits, g: u64) -> bool { unmap_queued(edits, g) || unmap_queued(edits, g.wrapping_sub(1)) }

pub struct TexMem<K> {
    recs: Vec<Option<Rec<K>>>,
    free_slots: Vec<u32>,
    slot_of: FastMap<u32, u32>,           // id -> slot; ids are never used again
    id_of: FastMap<u32, u32>,             // the host's handle -> id
    next_id: u32,
    pages: Vec<PageState>,
    by_va: FastMap<u64, Vec<(u32, u32)>>, // granule -> (record slot, granule of the record)
    dirty: VecDeque<u32>,                 // ids
    due: Vec<u32>,                        // ids offered for release
    due_mips: Vec<u32>,                   // ids with mips offered for release
    drops: Vec<Range>,                    // converted parts whose page is gone
    ended: Ended<K>,
    /// Page edits that are queued and not applied yet.
    /// Granule -> the page it gets, the edit's number, and whether its place among other work is fixed; in queue order.
    edits: Edits,
    edits_seen: u64,
    edits_to: FastMap<u32, Vec<u64>>,     // page -> granules
    open: Vec<Open>,                      // in the order of submission
    tokens: u64,
    done: u64,                            // every work item up to this position has been executed
    scan: u32,
    scanning: bool,
    frame: u64,
    stats: Stats,
    /// (texture, part) of `left_out`, until it is planned again, and the address of the first conversion that was left out.
    left: FastMap<(u32, u32), u64>,
    frame3d: u64,
    rows_ended: Vec<RowEnded>,
    lefts_ended: Vec<LeftEnded>,
    /// Counts for [TM_LEVELS]; None = off.
    levels: Option<Box<Levels>>,
}

/// What removed textures were made from, for `Rec::before`.
struct Ended<K> {
    at: FastMap<u64, Vec<(K, u64, Box<[Made]>)>>,   // address -> kind, number, parts
    order: VecDeque<(u64, u64)>,                    // address and number, oldest first; also of entries taken out since
    next: u64,
    parts: usize,
}
impl<K: PartialEq> Ended<K> {
    fn new() -> Self { Ended { at: FastMap::default(), order: VecDeque::new(), next: 0, parts: 0 } }
    fn take(&mut self, va: u64, which: impl Fn(&(K, u64, Box<[Made]>)) -> bool) -> Option<Box<[Made]>> {
        let l = self.at.get_mut(&va)?;
        let (_, _, made) = l.swap_remove(l.iter().position(which)?);
        if l.is_empty() { self.at.remove(&va); }
        self.parts -= made.len();
        Some(made)
    }
    /// Returns the bytes that fell out.
    fn put(&mut self, va: u64, kind: K, made: Box<[Made]>) -> u64 {
        self.next += 1;
        self.parts += made.len();
        self.order.push_back((va, self.next));
        self.at.entry(va).or_default().push((kind, self.next, made));
        let mut out = 0;
        while self.parts > ENDED_PARTS {
            let Some((va, n)) = self.order.pop_front() else { break };
            if let Some(m) = self.take(va, |e| e.1 == n) { out += m.iter().filter(|m| **m != NEVER).count() as u64 * PART; }
        }
        // Every entry has a part at least, so this also bounds the list.
        if self.order.len() > 2 * self.parts + 64 { let at = &self.at; self.order.retain(|(va, n)| at.get(va).is_some_and(|l| l.iter().any(|e| e.1 == *n))); }
        out
    }
}

impl<K: PartialEq> Default for TexMem<K> {
    fn default() -> Self { Self::new() }
}

/// The parts of granule `g` that hold some of [va, va + bytes).
fn parts_in(g: u64, va: u64, bytes: u64) -> u8 {
    let (lo, hi) = (va.max(g * GRANULE) - g * GRANULE, (va + bytes).min((g + 1) * GRANULE) - g * GRANULE);
    (lo / PART..=(hi - 1) / PART).fold(0, |m, p| m | 1 << p)
}

impl<K: PartialEq> TexMem<K> {
    pub fn new() -> Self {
        TexMem { recs: Vec::new(), free_slots: Vec::new(), slot_of: FastMap::default(), id_of: FastMap::default(), next_id: 1, pages: Vec::new(),
                 by_va: FastMap::default(), dirty: VecDeque::new(), due: Vec::new(), due_mips: Vec::new(), drops: Vec::new(), ended: Ended::new(),
                 edits: FastMap::default(), edits_seen: 0, edits_to: FastMap::default(), open: Vec::new(), tokens: 0, done: 0, scan: 1, scanning: false, frame: 1, left: FastMap::default(), frame3d: 0, rows_ended: Vec::new(), lefts_ended: Vec::new(),
                 stats: Stats::default(), levels: None }
    }

    fn rec(&self, id: u32) -> Option<&Rec<K>> { self.recs[*self.slot_of.get(&id)? as usize].as_ref() }
    fn rec_mut(&mut self, id: u32) -> Option<&mut Rec<K>> { self.recs[*self.slot_of.get(&id)? as usize].as_mut() }
    fn page(&mut self, p: u32) -> &mut PageState {
        check_page(p);
        if self.pages.len() <= p as usize { self.pages.resize_with(p as usize + 1, PageState::default); }
        &mut self.pages[p as usize]
    }

    // Textures

    /// The texture of this kind at this address, if there is one. A dropped descriptor does not end a record.
    pub fn find(&self, va: u64, kind: &K) -> Option<(u32, u32)> {
        let list = self.by_va.get(&Shape::first_granule(va))?;
        list.iter().filter_map(|&(s, _)| self.recs[s as usize].as_ref())
            .find(|r| r.shape.va == va && r.kind == *kind).map(|r| (r.id, r.handle))
    }

    /// Ids are never used again, and the port keeps two bits of them for itself.
    pub fn ids_left(&self) -> bool { self.next_id < 1 << 30 }
    /// A new texture. `page_at`: the physical page behind an address now (NO_PAGE = unmapped). It is asked in here so that
    /// a page edit is either seen by it or reported by `map` afterwards. The texture has no storage and nothing names it yet.
    pub fn add(&mut self, shape: Shape, kind: K, handle: u32, page_at: impl Fn(u64) -> u32) -> u32 {
        let n = Shape::granules(shape.va, shape.bytes);
        assert!(shape.part_mips.len() == n * PARTS);
        let pages: Vec<u32> = (0..n as u64).map(|g| page_at((shape.va / GRANULE + g) * GRANULE)).collect();
        assert!(self.ids_left());
        let id = self.next_id;
        self.next_id += 1;
        let slot = self.free_slots.pop().unwrap_or_else(|| { self.recs.push(None); self.recs.len() as u32 - 1 });
        let g0 = Shape::first_granule(shape.va);
        for (g, &p) in pages.iter().enumerate() {
            self.by_va.entry(g0 + g as u64).or_default().push((slot, g as u32));
            if p != NO_PAGE {
                self.page(p).users.push((slot, g as u32));
                self.stats.crowd = self.stats.crowd.max(self.pages[p as usize].users.len() as u64);
            }
        }
        let before = self.ended.take(shape.va, |e| e.0 == kind && e.2.len() == n * PARTS);
        let mut made = vec![NEVER; n * PARTS].into_boxed_slice();
        for (i, m) in made.iter_mut().enumerate() {
            let va = (g0 + (i / PARTS) as u64) * GRANULE;
            if shape.part_mips[i] != 0 && self.pages_to_come(va).any(|p| self.pages.get(p as usize).is_some_and(|p| p.gpu_at > self.done)) { *m = AHEAD; }
        }
        self.recs[slot as usize] = Some(Rec {
            id, kind, handle, edits: vec![0; pages.len()].into_boxed_slice(), maps: pages.into_boxed_slice(), made, shape,
            held: Held::Nothing, stale: true, queued: false, owned_left: false, left_at: 0, left_told: false, left_parts: 0, left_mips: 0, left_never: false, left_from: 0, ran: None, same_surface: false, fresh_name: false, released: false,
            busy: 0, holds: 0, hold_mips: 0, missed: MISSES_TO_RELEASE, since: Vec::new(), gone_at: 0, since_scan: 0, named_scan: 0, named_mips: 0, seen_scan: 0, seen_mips: 0,
            want: 0, old_want: 0, old_at: 0, idle: Vec::new(), lost: 0, whole: false, by_level: false, got: 0, put: Box::default(), before,
        });
        self.slot_of.insert(id, slot);
        self.id_of.insert(handle, id);
        self.stats.records += 1;
        id
    }

    /// The storage of this texture can only go back as a whole: its mips are not offered one by one.
    pub fn keep_whole(&mut self, id: u32) { if let Some(r) = self.rec_mut(id) { r.whole = true; } }

    /// The host's texture starts at the first mip in use, so only wanted mips are converted.
    pub fn by_level(&mut self, id: u32) { if let Some(r) = self.rec_mut(id) { r.by_level = true; r.put = vec![0; r.made.len()].into_boxed_slice(); } }

    /// The texture is gone for good; the caller releases its handle, after every plan made so far is `handed`. Returns it.
    pub fn remove(&mut self, id: u32) -> Option<u32> {
        let slot = self.slot_of.remove(&id)?;
        let mut r = self.recs[slot as usize].take()?;
        r.left_ends(self.frame, RowEnd::Removed, &mut self.stats, &mut self.lefts_ended);
        r.row_ends(self.frame3d, RowEnd::Removed, &mut self.stats, &mut self.rows_ended);
        if r.left_parts != 0 { self.left.retain(|k, _| k.0 != id); }
        if let Some(l) = &mut self.levels { l.forget(slot); }
        let g0 = Shape::first_granule(r.shape.va);
        for (g, &p) in r.maps.iter().enumerate() {
            let key = (slot, g as u32);
            if let Some(l) = self.by_va.get_mut(&(g0 + g as u64)) {
                l.retain(|x| *x != key);
                if l.is_empty() { self.by_va.remove(&(g0 + g as u64)); }
            }
            if p != NO_PAGE { drop_user(&mut self.pages[p as usize].users, key); }
        }
        // Each record is queued at most once, so this leaves no more than there are records.
        if self.dirty.len() > 2 * self.slot_of.len() + 64 { let ids = &self.slot_of; self.dirty.retain(|id| ids.contains_key(id)); }
        self.free_slots.push(slot);
        if self.id_of.get(&r.handle) == Some(&id) { self.id_of.remove(&r.handle); }
        self.stats.records -= 1;
        if r.held == Held::Storage { self.stats.holding -= 1; }
        let mut made = r.made;
        for (i, m) in made.iter_mut().enumerate() {
            *m = if m.page == NO_PAGE { r.before.as_ref().map_or(NEVER, |b| b[i]) } else { Made { ver: m.ver & !GONE, ..*m } };
        }
        if made.iter().any(|m| *m != NEVER) { self.stats.forgotten += self.ended.put(r.shape.va, r.kind, made); }
        Some(r.handle)
    }

    // Guest memory changes

    fn touch_rec(recs: &mut [Option<Rec<K>>], dirty: &mut VecDeque<u32>, slot: u32) {
        if let Some(r) = recs[slot as usize].as_mut() {
            r.stale = true;
            if r.live() && !r.queued { r.queued = true; dirty.push_back(r.id); }
        }
    }

    /// Bytes in `parts` of `page` changed, or may change from now on without a fault (`Writer::Cpu`).
    /// `at`: for work of the GPU, the host's position after it was queued; 0 when the bytes are there already.
    pub fn wrote(&mut self, page: u32, parts: u8, by: Writer, at: u64) { self.wrote_bytes(page, parts, 0, GRANULE, by, at); }
    /// Bytes [lo, hi) of the page, which lie in `parts`. Only for a surface does it matter which bytes of a part they are: a copy
    /// that has none of them stays as it is.
    pub fn wrote_bytes(&mut self, page: u32, parts: u8, lo: u64, hi: u64, by: Writer, at: u64) {
        if page == NO_PAGE || parts & 15 == 0 { return; }
        self.page(page);
        let Self { pages, recs, dirty, .. } = self;
        let pg = &mut pages[page as usize];
        pg.gpu_at = pg.gpu_at.max(at);
        for (p, v) in pg.ver.iter_mut().enumerate() {
            if parts >> p & 1 == 0 { continue; }
            *v += 1;
            if !matches!(by, Writer::Surface | Writer::Again) { pg.guest[p] = *v; }
        }
        if by == Writer::Cpu { pg.armed &= !parts; }
        // A CPU write: the old code has brought the surface's bytes back first. A GPU write by address: it counts as newer.
        match by {
            Writer::Surface => pg.own(parts & 15, lo, hi),
            Writer::Again => {}
            _ => pg.disown(parts),
        }
        // Does the write change bytes of part `i` of this shape?
        let met = |s: &Shape, i: usize| {
            if parts >> (i % PARTS) & 1 == 0 || s.part_mips[i] == 0 { return false; }
            let ((a, b), at) = (s.inside(i), (i % PARTS) as u64 * PART);
            by != Writer::Surface || at + a < hi && lo < at + b
        };
        let guest = pg.guest;
        for &(slot, g) in &pg.users {
            let hit = recs[slot as usize].as_mut().is_some_and(|r| {
                let mut hit = false;
                for p in (0..PARTS).filter(|p| parts >> p & 1 != 0) {
                    let i = g as usize * PARTS + p;
                    if met(&r.shape, i) { hit = true; continue; }
                    // As up to date as it was. One that lacks guest memory's bytes does not catch up with them.
                    if r.made[i].page == page && r.made[i].ver & !GONE >= guest[p] { r.made[i].ver += 1; }
                }
                hit
            });
            if hit { Self::touch_rec(recs, dirty, slot); }
        }
        // Textures that a queued edit will put on this page: work behind both needs them converted again behind both.
        if at == 0 || self.edits_to.is_empty() { return; }
        let Some(to) = self.edits_to.get(&page) else { return };
        for granule in to {
            if self.edits.get(granule).and_then(|l| l.last()).is_none_or(|x| x.0 != page) { continue; }
            for &(slot, g) in self.by_va.get(granule).into_iter().flatten() {
                let r = self.recs[slot as usize].as_mut().expect("by_va names a live record");
                for p in 0..PARTS {
                    let i = g as usize * PARTS + p;
                    if met(&r.shape, i) { r.made[i] = AHEAD; }
                }
                Self::touch_rec(&mut self.recs, &mut self.dirty, slot);
            }
        }
    }

    /// The named copies with wanted parts on the pages of `o` at its place in the queue that it does not cover yet.
    /// `unnamed_too`: also what only work in the queue may use (R2). It may be waiting for the stores in another queue.
    fn uncovered(&self, o: &Open, unnamed_too: bool, out: &mut Vec<Behind>) {
        let mut seen: HashSet<(u32, u32, u32), BuildHasherDefault<IdHasher>> = HashSet::default();
        for (tag, pages) in &o.tags {
            let first = out.len();
            for &(page, parts) in pages {
                let here = self.pages.get(page as usize).map_or(&[][..], |p| &p.users);
                let to_come = self.edits_to.get(&page).into_iter().flatten().filter_map(|g| self.by_va.get(g)).flatten();
                for &(slot, g) in here.iter().chain(to_come) {
                    let Some(r) = self.recs[slot as usize].as_ref().filter(|r| r.live() || unnamed_too && r.gone_at > self.done) else { continue };
                    let want = r.want | if unnamed_too { r.in_queue(self.done) } else { 0 };
                    if !self.pages_behind(r.shape.va / GRANULE + u64::from(g), o.edits, r.maps[g as usize]).contains(&page) { continue; }
                    for p in (0..PARTS).filter(|p| parts >> p & 1 != 0) {
                        let i = g as usize * PARTS + p;
                        let key = (*tag, r.id, i as u32);
                        if r.shape.part_mips[i] & want == 0 || o.covered.contains(&key) || !seen.insert(key) { continue; }
                        let (lo, hi) = r.shape.span(i);
                        let range = Range { id: r.id, handle: r.handle, va: r.shape.va, lo, hi, mips: r.job_mips() };
                        match out[first..].last_mut() {
                            Some(x) if x.range.id == r.id && x.range.hi == lo && !(p == 0 && cut_at(&self.edits, r.shape.va / GRANULE + u64::from(g))) => x.range.hi = hi,
                            _ => out.push(Behind { range, token: o.token, tag: *tag }),
                        }
                    }
                }
            }
        }
    }
    fn cover(&mut self, list: &[Behind]) {
        let Self { open, recs, slot_of, .. } = self;
        for b in list {
            let Some(o) = open.iter_mut().find(|o| o.token == b.token) else { continue };
            let Some(r) = slot_of.get(&b.range.id).and_then(|s| recs[*s as usize].as_ref()) else { continue };
            let at = r.shape.va % GRANULE;
            for i in (at + b.range.lo) / PART..=(at + b.range.hi - 1) / PART { o.covered.insert((b.tag, b.range.id, i as u32)); }
        }
    }
    /// Work that may store to `what` is about to be submitted, after its `plan` and `catch_up`: its stores behind the page
    /// edits announced so far and before the next one. (Work with page edits between its stores asks once for each stretch.) Fills `out` with the
    /// conversions that belong behind its stores. None when there are more than `cap` of them: then nothing has changed.
    pub fn may_store(&mut self, what: &[MayStore], cap: usize, page_at: impl Fn(u64) -> u32, out: &mut Vec<Behind>) -> Option<u64> {
        let mut o = Open { spans: Vec::with_capacity(what.len()), token: self.tokens + 1, edits: self.edits_seen, tags: Vec::with_capacity(what.len()), covered: HashSet::default(), moved: HashSet::default(), unsure: HashSet::default() };
        for w in what.iter().filter(|w| w.bytes != 0) {
            let mut pages = Vec::new();
            for g in w.va / GRANULE..=(w.va + w.bytes - 1) / GRANULE {
                let parts = parts_in(g, w.va, w.bytes);
                for page in self.pages_behind(g, o.edits, page_at(g * GRANULE)) {
                    if page != NO_PAGE && !pages.contains(&(page, parts)) { pages.push((page, parts)); }
                }
            }
            o.tags.push((w.tag, pages));
            o.spans.push((w.va, w.bytes));
        }
        self.uncovered(&o, true, out);
        if out.len() > cap { return None; }
        self.tokens = o.token;
        self.open.push(o);
        self.cover(out);
        Some(self.tokens)
    }
    /// Every submit calls this after its `plan`, while stores of earlier work are not reported: copies named since that work
    /// was submitted must be converted at the start of this one. Changes nothing, so the next submit gets them again: it may
    /// run before this one. The copies are out of date after `stored`, unless `caught_up` was said for them.
    pub fn catch_up(&self, out: &mut Vec<Behind>) { for o in &self.open { self.uncovered(o, false, out); } }
    /// These conversions of `catch_up` are queued, and all work queued from now on runs behind them.
    pub fn caught_up(&mut self, list: &[Behind]) { self.cover(list); }
    /// The work of `token` has ended and stored to `tags`; the writer says where the bytes are (`Raw`: in guest memory).
    /// `done` false: it failed, so anything may have been written and no conversion behind it counts.
    pub fn stored(&mut self, token: u64, tags: &[(u32, Writer)], done: bool) {
        let Some(n) = self.open.iter().position(|o| o.token == token) else { return };
        let o = self.open.remove(n);
        let mut moved = Vec::new();
        for (tag, pages) in &o.tags {
            let by = tags.iter().find(|t| t.0 == *tag).map(|t| t.1);
            if done && by.is_none() { continue; }
            let by = by.unwrap_or(Writer::Surface);
            for &(page, parts) in pages {
                // A covered copy that is up to date now was converted behind the store, or later. It stays up to date.
                moved.clear();
                self.page(page);
                for &(slot, g) in &self.pages[page as usize].users {
                    let Some(r) = self.recs[slot as usize].as_ref() else { continue };
                    for p in (0..PARTS).filter(|p| done && parts >> p & 1 != 0) {
                        let i = g as usize * PARTS + p;
                        if r.made[i] == (Made { page, ver: self.pages[page as usize].ver[p] }) && !o.unsure.contains(&(r.id, g)) && (o.covered.contains(&(*tag, r.id, i as u32)) || o.moved.contains(&(r.id, g))) { moved.push((slot, i)); }
                    }
                }
                self.wrote(page, parts, by, 0);
                for &(slot, i) in &moved {
                    let ver = self.pages[page as usize].ver[i % PARTS];
                    if let Some(r) = self.recs[slot as usize].as_mut() { r.made[i].ver = ver; }
                }
            }
        }
    }

    /// Parts of `page` that must stay write-protected (R4).
    pub fn armed(&self, page: u32) -> u8 { self.pages.get(page as usize).map_or(0, |p| p.armed) }
    /// Whether a texture lies on this part of the page, with storage or without: now, or once the queued edits are applied.
    pub fn covers(&self, page: u32, part: usize) -> bool {
        let on = |&(slot, g): &(u32, u32)| self.recs[slot as usize].as_ref().is_some_and(|r| r.shape.part_mips[g as usize * PARTS + part] != 0);
        self.pages.get(page as usize).is_some_and(|p| p.users.iter().any(on))
            || self.edits_to.get(&page).into_iter().flatten().filter_map(|g| self.by_va.get(g)).flatten().any(on)
    }

    /// A page edit is about to be queued; `map` follows when it is applied. Until then, a GPU write to these addresses that is
    /// reported lands on these pages, and one to these pages is seen at these addresses.
    /// Work queued later may still overtake it, and it may overtake work queued before: both pages are reckoned with. For an
    /// edit that unmaps, that is the page of before.
    pub fn edit_queued(&mut self, va: u64, pages: &[u32]) { self.announce(va, pages, false); }
    /// The same for an edit that runs behind all work queued before it and ahead of all work queued later.
    pub fn edit_queued_in_order(&mut self, va: u64, pages: &[u32]) { self.announce(va, pages, true); }
    fn announce(&mut self, va: u64, pages: &[u32], in_order: bool) {
        self.edits_seen += 1;
        for (i, &p) in pages.iter().enumerate() {
            let g = va / GRANULE + i as u64;
            self.edits.entry(g).or_default().push((p, self.edits_seen, in_order));
            if p == NO_PAGE { continue; }
            self.edits_to.entry(p).or_default().push(g);
            if in_order { continue; }
            // It may overtake work that is queued already, whose stores then land on this page.
            for o in &mut self.open {
                for ((_, pages), &(va, bytes)) in o.tags.iter_mut().zip(&o.spans) {
                    if va / GRANULE > g || (va + bytes - 1) / GRANULE < g { continue; }
                    let hit = (p, parts_in(g, va, bytes));
                    if !pages.contains(&hit) { pages.push(hit); }
                }
            }
        }
    }
    /// The pages that queued edits put at this address. An edit is announced before mem has checked it: one with a page number that
    /// no physical page has is refused there and never applied.
    pub fn pages_to_come(&self, va: u64) -> impl Iterator<Item = u32> + use<K> {
        let l = if self.edits.is_empty() { None } else { self.edits.get(&(va / GRANULE)) };
        l.cloned().unwrap_or_default().into_iter().map(|x| x.0).filter(|p| *p < PAGES_MAX)
    }
    /// Every page that granule `g` may have for work submitted behind the first `edits` page edits; `now` is there now.
    fn pages_behind(&self, g: u64, edits: u64, now: u32) -> Vec<u32> {
        let mut out = vec![now];
        for &(page, number, in_order) in self.edits.get(&g).into_iter().flatten() {
            if in_order && number > edits { break; }
            if in_order { out.clear(); }
            if !out.contains(&page) { out.push(page); }
        }
        out
    }
    /// The edit that puts `page` at granule `g` is applied; the ones queued before it are too, or were merged into it.
    /// Returns its number; 0 = nobody announced it, or its place is not fixed.
    fn edit_applied(&mut self, g: u64, page: u32) -> u64 {
        let Some(l) = self.edits.get_mut(&g) else { return 0 };
        let Some(n) = l.iter().position(|x| x.0 == page) else { return 0 };
        let number = if l[n].2 { l[n].1 } else { 0 };
        for (p, ..) in l.drain(..=n) {
            let Some(to) = self.edits_to.get_mut(&p) else { continue };
            if let Some(i) = to.iter().position(|x| *x == g) { to.swap_remove(i); }
            if to.is_empty() { self.edits_to.remove(&p); }
        }
        if l.is_empty() { self.edits.remove(&g); }
        number
    }

    /// Does a texture lie on one of the `n` granules from `va` on?
    pub fn any_at(&self, va: u64, n: usize) -> bool { (0..n as u64).any(|i| self.by_va.contains_key(&(va / GRANULE + i))) }

    /// The granules from `va` on are now backed by `pages` (NO_PAGE = unmapped).
    /// Returns the copies that got a new page and that are named or that work after `executed` may use.
    pub fn map(&mut self, va: u64, pages: &[u32], executed: u64) -> Vec<u32> {
        self.done = self.done.max(executed);
        let mut hit = Vec::new();
        for (i, &to) in pages.iter().enumerate() {
            let number = self.edit_applied(va / GRANULE + i as u64, to);
            // Only an edit that brings a page is a reason to keep what the part has.
            let more = self.edits.get(&(va / GRANULE + i as u64)).is_some_and(|l| l.iter().any(|x| x.0 != NO_PAGE));
            let Some(list) = self.by_va.get(&(va / GRANULE + i as u64)) else { continue };
            for &(slot, g) in list {
                let r = self.recs[slot as usize].as_mut().expect("by_va names a live record");
                let from = std::mem::replace(&mut r.maps[g as usize], to);
                if from == to && to != NO_PAGE {
                    // An edit that changes nothing. Parts that were waiting for it are not up to date yet.
                    if !more { for m in &mut r.made[g as usize * PARTS..][..PARTS] { if *m == AHEAD { *m = OLD; } } }
                    Self::touch_rec(&mut self.recs, &mut self.dirty, slot);
                    continue;
                }
                if let Some(l) = &mut self.levels { l.touch(slot); }
                r.edits[g as usize] = r.edits[g as usize].wrapping_add(1);
                for o in &mut self.open {
                    if number == 0 { o.unsure.insert((r.id, g)); } else if o.edits < number { o.moved.insert((r.id, g)); }
                }
                for p in 0..PARTS {
                    let i = g as usize * PARTS + p;
                    if r.made[i].gone() { r.made[i] = NEVER; }
                    if r.made[i] == NEVER { continue; }
                    let gone = to == NO_PAGE && !more;
                    if r.made[i] != AHEAD || !more { r.made[i] = if gone { NEVER } else { OLD }; }
                    if !gone || r.held != Held::Storage { continue; }
                    let (lo, hi) = r.shape.span(i);
                    match self.drops.last_mut() {
                        Some(x) if x.id == r.id && x.hi == lo => x.hi = hi,
                        _ => { r.busy += 1; self.drops.push(Range { id: r.id, handle: r.handle, va: r.shape.va, lo, hi, mips: r.job_mips() }); }
                    }
                }
                if from != NO_PAGE { drop_user(&mut self.pages[from as usize].users, (slot, g)); }
                if to != NO_PAGE {
                    check_page(to);
                    if self.pages.len() <= to as usize { self.pages.resize_with(to as usize + 1, PageState::default); }
                    self.pages[to as usize].users.push((slot, g));
                    self.stats.crowd = self.stats.crowd.max(self.pages[to as usize].users.len() as u64);
                    if (r.live() || r.gone_at > executed) && hit.last() != Some(&r.id) { hit.push(r.id); }
                    Self::touch_rec(&mut self.recs, &mut self.dirty, slot);
                }
            }
        }
        hit
    }

    /// Converted parts that lost their page since the last call: their storage can go back once the GPU is done with them.
    /// The caller says `handed` for them too.
    pub fn take_drops(&mut self, out: &mut Vec<Range>) { out.append(&mut self.drops); }

    // Who can reach a texture

    /// A descriptor of the texture is about to be written or copied. `mips`: the mips it can reach. True: the copy may be out
    /// of date, so a conversion now would not be for nothing.
    pub fn name(&mut self, id: u32, mips: u16) -> bool {
        let (scan, done, edits) = (self.scan, self.done, if self.edits.is_empty() { 0 } else { self.edits_seen });
        let Some(&slot) = self.slot_of.get(&id) else { return false };
        let Some(r) = self.recs[slot as usize].as_mut() else { return false };
        if r.named_scan != scan { r.named_scan = scan; r.named_mips = 0; }
        r.named_mips |= mips;
        let used = r.in_queue(done) | if r.live() || r.gone_at > done { r.want } else { 0 };
        if mips & !used != 0 { r.used_since(mips & !used, edits); }
        let was = r.in_use();
        r.back();
        r.released = false;
        r.fresh_name = true;
        for m in [&mut r.old_want, &mut r.lost] { *m &= !mips; }
        r.not_idle(mips);
        if mips & !r.want != 0 || r.owned_left { r.want |= mips; r.stale = true; }
        r.row_begins(mips, self.frame3d);
        if let Some(l) = &mut self.levels && was != r.in_use() { l.touch(slot); }
        if r.stale && !r.queued { r.queued = true; self.dirty.push_back(id); }
        r.stale
    }

    /// Work that uses the texture without a descriptor is about to be submitted: named, and its storage stays until `let_go`,
    /// which the caller says when the work is in the queue.
    pub fn hold(&mut self, id: u32, mips: u16) -> bool {
        let stale = self.name(id, mips);
        if let Some(r) = self.rec_mut(id) { r.busy += 1; r.holds += 1; r.hold_mips |= mips; }
        stale
    }
    /// Naming it again makes the scans start over, so what they note as its last use is not before that work.
    pub fn let_go(&mut self, id: u32, mips: u16) {
        self.name(id, mips);
        if let Some(r) = self.rec_mut(id) {
            r.busy -= 1;
            r.holds -= 1;
            if r.holds == 0 { r.hold_mips = 0; }
        }
    }

    /// A scan of every descriptor heap begins. Every descriptor named so far is in its heap; one written from now on is
    /// reported by `name`.
    pub fn scan_begin(&mut self) { self.scan = self.scan.wrapping_add(1).max(1); self.scanning = true; }
    /// The scan found a descriptor of the texture.
    pub fn scan_saw(&mut self, id: u32, mips: u16) {
        let scan = self.scan;
        let Some(r) = self.rec_mut(id) else { return };
        if r.seen_scan != scan { r.seen_scan = scan; r.seen_mips = 0; }
        r.seen_mips |= mips;
    }
    /// The scan is over. `complete`: it read every heap; otherwise it proves nothing and changes nothing. `queued`: the
    /// host's position after the last work queued so far.
    pub fn scan_end(&mut self, complete: bool, queued: u64) {
        if !std::mem::replace(&mut self.scanning, false) || !complete { return; }
        self.stats.scans += 1;
        self.due.clear();
        self.due_mips.clear();
        for (slot, r) in self.recs.iter_mut().enumerate() {
            let Some(r) = r else { continue };
            let was = r.in_use();
            let (seen, named) = (r.seen_scan == self.scan, r.named_scan == self.scan || r.holds != 0);
            if r.named_scan != self.scan { r.named_mips = 0; }
            let since = std::mem::take(&mut r.since_scan);
            if !seen && !named { self.stats.wasted += since; }
            if seen || named {
                // What only the scan knows of was copied in behind our back, nobody knows when.
                if seen && !r.since.is_empty() { r.used_since(r.seen_mips & !r.named_mips & if r.live() { !r.want } else { !0 }, 0); }
                r.back();
                let want = if seen { r.seen_mips } else { 0 } | r.named_mips | r.hold_mips;
                if want & !r.want != 0 { r.stale = true; }
                r.add_idle(r.old_want, queued);
                r.not_idle(want);
                r.old_want = r.want & !want;
                r.old_at = queued;
                r.want = want;
                if !r.idle.is_empty() && !r.whole && r.held == Held::Storage { self.due_mips.push(r.id); }
                if std::mem::take(&mut r.released) || r.lost & want != 0 { self.stats.bad_use += 1; }
                r.lost &= !want;
                r.row_begins(want, self.frame3d);
                if r.stale && !r.queued { r.queued = true; self.dirty.push_back(r.id); }
            } else {
                // The last scan that counts: a descriptor can hide from the scan before, be used, and be overwritten before this one.
                if r.missed < MISSES_TO_RELEASE { r.gone_at = queued; }
                r.left_ends(self.frame, RowEnd::Unnamed, &mut self.stats, &mut self.lefts_ended);
                r.row_ends(self.frame3d, RowEnd::Unnamed, &mut self.stats, &mut self.rows_ended);
                r.missed = r.missed.saturating_add(1);
                // Mips that the scan before missed as well do not wait for the rest of the copy, which newer work may still use.
                let old = std::mem::take(&mut r.old_want);
                r.add_idle(old, queued);
                if !r.idle.is_empty() && !r.whole && r.held == Held::Storage { self.due_mips.push(r.id); }
                if r.missed >= MISSES_TO_RELEASE && r.held == Held::Storage { self.due.push(r.id); }
            }
            if let Some(l) = &mut self.levels && was != r.in_use() { l.touch(slot as u32); }
        }
    }

    // Conversion

    /// What must be converted now: every named copy that may be out of date, oldest first. Stops after the copy that reaches
    /// `max_bytes`; the rest stays queued and counts as `late`. `plan` is appended to.
    pub fn plan(&mut self, max_bytes: u64, plan: &mut Plan) {
        let start = plan.bytes;
        while plan.bytes - start < max_bytes {
            let Some(id) = self.dirty.pop_front() else { break };
            if let Some(r) = self.rec_mut(id) { r.queued = false; }
            self.plan_one(id, false, plan);
        }
        self.stats.late = self.dirty.len() as u64;
    }

    /// The same for one copy. `unnamed_too`: also when no descriptor names it, or some mips, any more (R2).
    pub fn plan_one(&mut self, id: u32, unnamed_too: bool, plan: &mut Plan) {
        let Some(&slot) = self.slot_of.get(&id) else { return };
        let Self { recs, pages, stats, edits, done, frame, left, frame3d, rows_ended, lefts_ended, levels, .. } = self;
        let Some(r) = recs[slot as usize].as_mut() else { return };
        if !r.stale || !(r.live() || unnamed_too) { return; }
        let had = r.held == Held::Storage;
        let take_owned = plan.edit.is_none() && std::mem::replace(&mut r.fresh_name, false);
        let count = levels.is_some();
        if !had { r.ran = None; }
        let mut made_up = |r: &mut Rec<K>, i: usize, stats: &mut Stats| {
            if !count && !r.by_level { return; }
            let ran = r.ran.get_or_insert_with(|| vec![0; r.made.len()].into());
            ran[i] = ran[i].saturating_add(1);
            if r.left_parts == 0 || left.remove(&(id, i as u32)).is_none() { return; }
            stats.left_out_made += 1;
            r.left_parts -= 1;
            if r.left_parts == 0 {
                r.row_ends(*frame3d, RowEnd::Filled, stats, rows_ended);
                (r.left_mips, r.left_never) = (0, false);
            }
        };
        let want = r.want | if unnamed_too { r.in_queue(*done) } else { 0 };
        let first_range = plan.ranges.len();
        r.stale = false;
        r.owned_left = false;
        // The mips that are converted from here on, and those among them that parts, up to date as they are, do not have.
        let mut fresh_mips = 0;
        if r.by_level {
            if !had { r.got = 0; }
            fresh_mips = want & !r.got;
            r.got = r.got & r.old_want | want;
            for m in &mut r.put { *m &= if had { !fresh_mips } else { 0 }; }
            if fresh_mips != 0 && let Some(ran) = &mut r.ran { for (n, m) in ran.iter_mut().zip(&r.put) { if *m == 0 { *n = 0; } } }
        }
        let mips = r.job_mips();
        for i in 0..r.made.len() {
            let (page, p) = (r.maps[i / PARTS], i % PARTS);
            if had && r.shape.part_mips[i] & fresh_mips != 0 && r.made[i].page != NO_PAGE && !r.made[i].gone() { r.made[i] = OLD; }
            let last = r.made[i];
            // A part that is not converted now holds nothing in a new storage, whatever the released one had there.
            if !had && last != AHEAD { r.made[i] = NEVER; }
            if r.shape.part_mips[i] & want == 0 { continue; }
            let g = r.shape.va / GRANULE + (i / PARTS) as u64;
            // The newest edit unmaps the part. Queued in order: the work of this sync finds no page, so there is nothing to
            // read. Otherwise that work may run first and reads the page of now. `map` voids the part in both cases.
            let unmap = if plan.edit.is_some() || edits.is_empty() { None } else { edits.get(&g).and_then(|l| l.last()).filter(|x| x.0 == NO_PAGE) };
            if unmap.is_some_and(|x| x.2) { continue; }
            let cut = plan.edit.is_none() && p == 0 && cut_at(edits, g);
            if last == AHEAD {
                // It counts as up to date only after the edit, which makes it stale again. At another edit before that one,
                // the work between the two needs the bytes of now.
                r.made[i] = if plan.edit.is_some() { r.stale = true; AHEAD } else { OLD };
                if unmap.is_some() { let (lo, hi) = r.shape.span(i); stats.before_unmap += hi - lo; }
                if plan.edit.is_none() || page != NO_PAGE {
                    made_up(r, i, stats);
                    if page != NO_PAGE && let Some(m) = r.put.get_mut(i) { *m |= r.shape.part_mips[i] & mips; }
                    Self::range(r, i, cut, plan, first_range, stats);
                }
                continue;
            }
            if page == NO_PAGE { continue; }
            // An edit queued in order brings another page before this could run, and converts it there. It cannot export: a
            // part that needs that is still converted here. An edit that this work may overtake is no reason to skip.
            // At another edit: the same when all work that uses the copy is behind the later one.
            if !edits.is_empty() && let Some(l) = edits.get(&(r.shape.va / GRANULE + (i / PARTS) as u64)) {
                let to = l.last().map_or(page, |x| x.0);
                let owned = pages.get(to as usize).is_some_and(|t| t.owns(p, r.shape.inside(i)));
                let behind = if plan.edit.is_none() { u64::MAX } else { r.edits_before(r.shape.part_mips[i] & want) };
                if !owned && l.iter().any(|x| x.0 != page && x.2 && x.1 <= behind) { continue; }
            }
            let pg = &mut pages[page as usize];
            let now = Made { page, ver: pg.ver[p] };
            if had && last == now { continue; }
            // At a page edit: work queued behind the edit writes this page. The work before that write needs the bytes of now,
            // but the copy does not stay up to date.
            let passing = plan.edit.is_some_and(|executed| pg.gpu_at > executed);
            if passing { r.stale = true; if had && last.page != NO_PAGE && !last.gone() { continue; } }
            let (lo, hi) = r.shape.span(i);
            let owned = pg.owns(p, r.shape.inside(i));
            let leave = owned && !take_owned;
            if leave {
                // Left at a page edit, it stays queued for the next sync when that will take it.
                r.owned_left = true;
                r.stale |= r.fresh_name;
            } else if owned {
                let va = r.shape.va / GRANULE * GRANULE + i as u64 * PART;
                plan.exports.push(Export { va, bytes: PART, page, part: p as u8, ver: now.ver });
            }
            // Also a part that is left: the CPU's next store there makes guest memory the newest.
            if pg.armed >> p & 1 == 0 && !passing {
                pg.armed |= 1 << p;
                match plan.arm.last_mut() {
                    Some(a) if a.page == page => a.parts |= 1 << p,
                    _ => plan.arm.push(Arm { page, parts: 1 << p }),
                }
            }
            // Left, and the copy already shows what this page has. If not, guest memory is still better than another page's bytes, older ones or
            // none: a surface's bytes that came home may be followed at once by a late report of the same draw, before this plan.
            if leave && had && last.page == page && !last.gone() && last.ver >= pg.guest[p] { continue; }
            r.made[i] = if passing { OLD } else if leave { Made { page, ver: now.ver - 1 } } else { now };   // `owned`: written at least once
            let before = r.before.as_mut().map_or(NEVER, |b| std::mem::replace(&mut b[i], NEVER));
            if last == now || last == (Made { page, ver: now.ver | GONE }) || before == now { stats.refilled += hi - lo; }
            if unmap.is_some() { stats.before_unmap += hi - lo; }
            made_up(r, i, stats);
            if let Some(m) = r.put.get_mut(i) { *m |= r.shape.part_mips[i] & mips; }
            Self::range(r, i, cut, plan, first_range, stats);
        }
        if !r.owned_left { r.left_ends(*frame, RowEnd::Filled, stats, lefts_ended); } else if r.left_at == 0 { r.left_at = *frame; }
        if !had && plan.ranges.len() > first_range {
            r.held = Held::Storage;
            stats.holding += 1;
        }
    }
    /// `cut`: do not go on with the range before.
    fn range(r: &mut Rec<K>, i: usize, cut: bool, plan: &mut Plan, first_range: usize, stats: &mut Stats) {
        let (lo, hi) = r.shape.span(i);
        plan.bytes += hi - lo;
        r.since_scan += hi - lo;
        stats.converted += hi - lo;
        match plan.ranges[first_range..].last_mut() {
            Some(x) if x.hi == lo && !cut => x.hi = hi,
            _ => { r.busy += 1; plan.ranges.push(Range { id: r.id, handle: r.handle, va: r.shape.va, lo, hi, mips: r.job_mips() }); }
        }
    }
    /// The host has queued these exports: what is converted after this call reads the surface's bytes. Copies that were left
    /// alone for them can go on.
    pub fn exported(&mut self, exports: &[Export]) {
        let Self { pages, recs, dirty, .. } = self;
        for e in exports {
            let pg = &mut pages[e.page as usize];
            if pg.ver[e.part as usize] != e.ver { continue; }   // written again meanwhile
            pg.disown(1 << e.part);
            for &(slot, _) in &pg.users { if recs[slot as usize].as_ref().is_some_and(|r| r.owned_left) { Self::touch_rec(recs, dirty, slot); } }
        }
    }
    /// The first mip that the copy has to have; u32::MAX = none. Named or held, or used by work that may not have ended, or converted
    /// (by_level). `named`: only what is named or held now.
    pub fn first_mip(&self, id: u32, named: bool) -> u32 {
        let Some(r) = self.rec(id) else { return u32::MAX };
        let mut m = r.hold_mips | r.in_use();
        if !named && (r.live() || r.held == Held::Storage) { m |= r.want | r.old_want | r.got | r.idle.iter().fold(0, |m, x| m | x.0); }
        if m == 0 { u32::MAX } else { m.trailing_zeros() }
    }
    /// The mips of a `by_level` copy in use that are about to get more than they have: a part of them has a page, or a queued edit
    /// brings one, and no conversion has been planned for it yet; or one is planned that the host has not queued. A part without
    /// a page is not waited for. For every texture this ends by itself: at the next sync, or when the page goes.
    pub fn due(&self, id: u32) -> u16 {
        let Some(r) = self.rec(id) else { return 0 };
        if !r.by_level || !r.live() { return 0; }
        if r.busy > r.holds { return r.want; }
        let mut due = 0;
        for (i, put) in r.put.iter().enumerate() {
            let lacks = r.shape.part_mips[i] & r.want & !put;
            if lacks & !due == 0 { continue; }
            let page = r.maps[i / PARTS];
            let l = if self.edits.is_empty() { None } else { self.edits.get(&(r.shape.va / GRANULE + (i / PARTS) as u64)) };
            // The last edit decides if it runs in order; otherwise the work may find any of these pages.
            let comes = match l.map(|l| l.as_slice()) {
                None | Some([]) => page != NO_PAGE,
                Some([.., (p, _, true)]) => *p != NO_PAGE,
                Some(l) => page != NO_PAGE || l.iter().any(|x| x.0 != NO_PAGE),
            };
            if comes { due |= lacks; }
        }
        due
    }
    /// The host has queued these conversions (or taken note of these drops).
    pub fn handed(&mut self, ranges: &[Range]) {
        for x in ranges { if let Some(r) = self.rec_mut(x.id) { r.busy -= 1; } }
    }

    // Release

    /// Copies whose storage goes back now (R3), at most `max`. The caller calls `freed` for each one, then releases it.
    /// `executed`: every work item up to this queue position has been executed. One that must wait, or that is busy, is
    /// offered again by the next scan.
    pub fn take_free(&mut self, max: usize, executed: u64, out: &mut Vec<Free>) {
        self.done = self.done.max(executed);
        while out.len() < max {
            let Some(id) = self.due.pop() else { break };
            if let Some(r) = self.rec(id) {
                if r.missed >= MISSES_TO_RELEASE && r.held == Held::Storage && r.busy == 0 && r.gone_at <= executed { out.push(Free { id, handle: r.handle }); }
            }
        }
    }
    /// The storage of `id` goes back. False: it was named meanwhile, or has none, and keeps what it has.
    pub fn freed(&mut self, id: u32) -> bool {
        let Some(r) = self.rec_mut(id) else { return false };
        if r.held != Held::Storage || r.missed < MISSES_TO_RELEASE { return false; }
        r.held = Held::Nothing;
        r.stale = true;
        r.released = true;
        r.lost = 0;
        r.got = 0;
        r.put.fill(0);
        self.stats.holding -= 1;
        self.stats.releases += 1;
        true
    }
    /// Parts of copies in use whose storage goes back now, because no mip in them has been in use for two scans: appended to
    /// `out`; one empty range when only mips without parts went. Looks at `max` copies at most and returns how many it did; 0 = none is left. The caller tells the host before
    /// anyone can plan again, then says `handed`. `executed` as in `take_free`.
    pub fn take_mips(&mut self, max: usize, executed: u64, out: &mut Vec<Range>) -> usize {
        self.done = self.done.max(executed);
        let mut n = 0;
        while n < max {
            let Some(id) = self.due_mips.pop() else { break };
            n += 1;
            let Some(&slot) = self.slot_of.get(&id) else { continue };
            let Some(r) = self.recs[slot as usize].as_mut() else { continue };
            if r.held != Held::Storage || r.busy != 0 { continue; }
            let ready = r.idle.iter().filter(|x| x.1 <= executed).fold(0, |m, x| m | x.0);
            let waiting = r.idle.iter().fold(0, |m, x| m | x.0) & !ready;
            let (keep, first) = (r.want | r.old_want | r.hold_mips | waiting, out.len());
            let mut later = 0;
            for i in 0..r.made.len() {
                let mips = r.shape.part_mips[i];
                if mips & ready == 0 || mips & keep != 0 || !r.made[i].held() { continue; }
                // A queued edit brings bytes here that work behind it may use.
                if r.made[i] == AHEAD { later |= mips & ready; continue; }
                r.made[i] = if r.made[i].page == NO_PAGE { NEVER } else { Made { ver: r.made[i].ver | GONE, ..r.made[i] } };
                let (lo, hi) = r.shape.span(i);
                self.stats.trimmed += hi - lo;
                match out[first..].last_mut() {
                    Some(x) if x.hi == lo => x.hi = hi,
                    _ => { r.busy += 1; out.push(Range { id, handle: r.handle, va: r.shape.va, lo, hi, mips: r.job_mips() }); }
                }
            }
            // Their pages went before, so no part is left. A host that keeps the levels in one piece has to hear of it all the same.
            if ready & !later != 0 && out.len() == first { r.busy += 1; out.push(Range { id, handle: r.handle, va: r.shape.va, lo: 0, hi: 0, mips: 0 }); }
            r.lost |= ready & !later;
            r.not_idle(ready & !later);
            r.got &= !(ready & !later);
            for m in &mut r.put { *m &= !(ready & !later); }
        }
        n
    }
    /// Nothing names it, it has no storage, and it is not to be kept for work of the last scan.
    pub fn unused(&self, id: u32) -> bool {
        self.rec(id).is_some_and(|r| r.held == Held::Nothing && r.missed >= MISSES_TO_RELEASE)
    }
    /// The host refused to release it: the storage is still there, with nothing in it that counts.
    pub fn not_freed(&mut self, id: u32) {
        let Some(r) = self.rec_mut(id) else { return };
        if r.held == Held::Storage { return; }
        r.held = Held::Storage;
        r.released = false;
        r.got = 0;
        r.put.fill(0);
        r.made.fill(NEVER);
        self.stats.holding += 1;
        self.stats.releases -= 1;
    }

    // The levels of large textures, counted

    pub fn count_levels(&mut self) { self.levels.get_or_insert_default(); }
    /// `mips` = (offset, bytes, mip, slice), slice by slice; `bytes` and `pieces` per mip.
    pub fn watch_levels(&mut self, id: u32, mips: impl IntoIterator<Item = (u64, u64, u32, u32)>, bytes: [u64; 16], pieces: [u32; 16]) {
        let (Some(&slot), Some(l)) = (self.slot_of.get(&id), &mut self.levels) else { return };
        let Some(r) = self.recs[slot as usize].as_ref() else { return };
        let (base, mut slices) = (r.shape.va % GRANULE, 1);
        let spans = mips.into_iter().filter(|m| m.1 != 0 && m.2 < 16).map(|(at, len, mip, slice)| {
            slices = slices.max(slice + 1);
            Span { slice, mip: mip as u8, lo: ((base + at) / GRANULE) as u32, hi: ((base + (at + len).min(r.shape.bytes) - 1) / GRANULE) as u32 }
        }).collect();
        l.watch(slot, spans, slices, bytes, pieces);
    }
    /// The textures that changed since the last call, for `look_at`.
    pub fn changed_levels(&mut self) -> Vec<u32> { self.levels.as_mut().map_or(Vec::new(), |l| l.take_list()) }
    pub fn look_at(&mut self, slots: &[u32]) {
        let Some(l) = &mut self.levels else { return };
        for &s in slots { if let Some(r) = self.recs[s as usize].as_ref() { l.look(s, r.in_use(), &r.maps); } }
    }
    /// Now, and since the last call.
    pub fn level_counts(&mut self) -> (Sums, Frame) { self.levels.as_mut().map_or_else(Default::default, |l| (l.sums, l.take_frame())) }

    // Reading the state (statistics, the picture check, tests)

    pub fn stats(&self) -> Stats {
        let mut s = Stats { behind: self.recs.iter().flatten().filter(|r| r.live() && r.owned_left).count() as u64, ..self.stats };
        for r in self.recs.iter().flatten().filter(|r| r.live() && r.left_at != 0 && self.frame - r.left_at > 1) {
            s.left_long[usize::from(r.same_surface)] += 1;
            s.left_frames[usize::from(r.same_surface)] += self.frame - r.left_at;
        }
        for r in self.recs.iter().flatten().filter(|r| r.left_from != 0) {
            s.left_row_open += 1;
            let n = (self.frame3d + 1).saturating_sub(r.left_from);
            if n != 0 { r.row_count(n, &mut s); }
        }
        for &(id, i) in self.left.keys() {
            let Some(r) = self.rec(id) else { continue };
            if r.maps[i as usize / PARTS] == NO_PAGE { s.left_out_gone += 1; }
            else if r.live() && !r.stale && !r.owned_left && r.shape.part_mips[i as usize] & r.want != 0 { s.left_out_owed += 1; }
        }
        s
    }
    /// A frame has ended. Only for `left_long`.
    pub fn frame(&mut self) { self.frame += 1; }
    /// The number of the 3D frame now. Only for `left_row`.
    pub fn frame3d(&mut self, n: u64) { self.frame3d = n; }
    /// Stretches of `left_row` that have ended since the last call, `ROWS_TOLD` in all.
    pub fn rows_ended(&mut self) -> Vec<RowEnded> { std::mem::take(&mut self.rows_ended) }
    /// The same of `left_long`.
    pub fn lefts_ended(&mut self, max: usize) -> Vec<LeftEnded> { let n = max.min(self.lefts_ended.len()); self.lefts_ended.drain(..n).collect() }
    /// Those that have not ended, the longest first. `how` says nothing yet.
    pub fn lefts_open(&self) -> Vec<LeftEnded> {
        let mut l: Vec<_> = self.recs.iter().flatten().filter(|r| r.live() && r.left_at != 0 && self.frame - r.left_at > 1)
            .map(|r| LeftEnded { id: r.id, va: r.shape.va, bytes: r.shape.bytes, from: r.left_at, frames: self.frame - r.left_at, how: RowEnd::Filled }).collect();
        l.sort_by_key(|x| std::cmp::Reverse(x.frames));
        l
    }
    /// The host has left out a conversion of guest bytes [va, va + bytes) into `handle`: none of their pages is mapped any more. `map`
    /// has said so before. A part of a `by_level` copy that nothing else was ever planned for is one that lacks everything again (`due`); the rest is
    /// counted, for other copies only with `count_levels`. (texture, whether it is named and wants them, whether they pass for converted here, whether nothing was ever converted there).
    pub fn left_out(&mut self, handle: u32, va: u64, bytes: u64) -> Option<(u32, bool, bool, bool)> {
        let id = self.by_handle(handle)?;
        let r = self.recs[*self.slot_of.get(&id)? as usize].as_mut()?;
        if self.levels.is_none() && !r.by_level { return None; }
        let base = r.shape.va / GRANULE * GRANULE;
        let (mut named, mut wrong, mut never) = (false, false, false);
        for i in (va.max(base) - base) / PART..=(va + bytes - 1).checked_sub(base)? / PART {
            let i = i as usize;
            if i >= r.made.len() { break; }
            let wants = r.live() && r.shape.part_mips[i] & r.want != 0;
            let page = r.maps[i / PARTS];
            let bad = page != NO_PAGE && r.made[i] == (Made { page, ver: self.pages[page as usize].ver[i % PARTS] });
            self.stats.left_out_named += u64::from(wants);
            self.stats.left_out_wrong += u64::from(bad);
            // The same one twice: another plan of it. Another address: another level or slice of the same plan.
            let again = self.left.get(&(id, i as u32)).copied();
            if again.is_none() { self.left.insert((id, i as u32), va); r.left_parts += 1; }
            if again.is_none_or(|x| x == va) && let Some(ran) = &mut r.ran { ran[i] = ran[i].saturating_sub(1); }
            let none = r.ran.as_ref().is_none_or(|x| x[i] == 0);
            // Converted or planned from the page that is there now: that stays. All else is planned again when a page is there, so `due` ends.
            if none && (page == NO_PAGE || r.made[i].page != page) && let Some(m) = r.put.get_mut(i) { *m = 0; }
            r.left_mips |= r.shape.part_mips[i];
            r.left_never |= none;
            if wants { r.row_begins(r.want, self.frame3d); }
            named |= wants; wrong |= bad; never |= none;
        }
        Some((id, named, wrong, never))
    }
    /// A surface of the same description is made at the address of this copy. True when something names the copy.
    pub fn same_surface(&mut self, id: u32) -> bool {
        let Some(r) = self.rec_mut(id) else { return false };
        r.same_surface = true;
        r.live()
    }
    /// Copies that are `behind` for more than one frame now and were not told of yet, up to `max`; whether `same_surface`.
    pub fn left_longer(&mut self, max: usize) -> Vec<(u32, bool)> {
        let frame = self.frame;
        self.recs.iter_mut().flatten().filter(|r| r.live() && r.left_at != 0 && frame - r.left_at > 1 && !r.left_told).take(max)
            .map(|r| { r.left_told = true; (r.id, r.same_surface) }).collect()
    }
    /// Named copies that were converted from bytes [lo, hi) of this page and lack what guest memory got there since. Counted only.
    pub fn lacking(&self, page: u32, lo: u64, hi: u64, out: &mut Vec<u32>) {
        let Some(pg) = self.pages.get(page as usize) else { return };
        for &(slot, g) in &pg.users {
            let Some(r) = self.recs[slot as usize].as_ref().filter(|r| r.live()) else { continue };
            let lacks = (0..PARTS).any(|p| {
                let (i, at) = (g as usize * PARTS + p, p as u64 * PART);
                if r.shape.part_mips[i] & r.want == 0 { return false; }
                let ((a, b), m) = (r.shape.inside(i), r.made[i]);
                at + a < hi && lo < at + b && m.page == page && m.ver & !GONE < pg.guest[p]
            });
            if lacks && !out.contains(&r.id) { out.push(r.id); }
        }
    }
    pub fn queue_len(&self) -> usize { self.dirty.len() }
    pub fn holds(&self, id: u32) -> bool { self.rec(id).is_some_and(|r| r.held == Held::Storage) }
    pub fn named(&self, id: u32) -> bool { self.rec(id).is_some_and(|r| r.live()) }
    pub fn place(&self, id: u32) -> Option<(u64, u64)> { self.rec(id).map(|r| (r.shape.va, r.shape.bytes)) }
    pub fn handle(&self, id: u32) -> Option<u32> { self.rec(id).map(|r| r.handle) }
    /// (id, handle, holds storage, named, bytes) of every record.
    pub fn each(&self) -> impl Iterator<Item = (u32, u32, bool, bool, u64)> + '_ {
        self.recs.iter().flatten().map(|r| (r.id, r.handle, r.held == Held::Storage, r.live(), r.shape.bytes))
    }
    /// The parts of `id` that are up to date now.
    pub fn claims(&self, id: u32, mut f: impl FnMut(Claim)) {
        let Some(r) = self.rec(id) else { return };
        for i in 0..r.made.len() {
            let Some(ver) = self.claim_ver(id, i as u32) else { continue };
            let (lo, hi) = r.shape.span(i);
            f(Claim { va: r.shape.va, lo, hi, page: r.maps[i / PARTS], part: (i % PARTS) as u32, index: i as u32, ver });
        }
    }
    /// A stamp, never 0, of what part `index` of `id` was made from, if the copy is up to date there: the page's version, and
    /// how often the address got another page. (A page can go and come back at the same version.)
    /// The part at byte `lo` has nothing now. Asked when a drop that was queued earlier runs: a page edit that ran before it
    /// may have made the part again, and then its storage stays.
    pub fn given_back(&self, id: u32, lo: u64) -> bool {
        let Some(r) = self.rec(id) else { return false };
        let i = ((r.shape.va % GRANULE + lo) / PART) as usize;
        r.made.get(i).is_some_and(|m| !m.held())
    }
    /// See `Rec::last_use`; `lo` as in `given_back`. A host may ask it for a part that just lost its page, to give the tile
    /// back before all queued work has ended.
    pub fn last_use(&self, id: u32, lo: u64) -> u64 {
        self.rec(id).map_or(0, |r| r.last_use(((r.shape.va % GRANULE + lo) / PART) as usize))
    }
    pub fn claim_ver(&self, id: u32, index: u32) -> Option<u64> {
        let (r, i) = (self.rec(id)?, index as usize);
        let page = *r.maps.get(i / PARTS)?;
        if r.held != Held::Storage || page == NO_PAGE { return None; }
        let now = Made { page, ver: self.pages[page as usize].ver[i % PARTS] };
        (r.made[i] == now).then(|| u64::from(r.edits[i / PARTS]) << 40 | (now.ver + 1) & 0xff_ffff_ffff)
    }
    pub fn by_handle(&self, handle: u32) -> Option<u32> { self.id_of.get(&handle).copied() }

    /// Panics when a rule is broken. For tests; walks everything.
    pub fn verify(&self) {
        let mut queued: FastMap<u32, u32> = FastMap::default();
        for id in &self.dirty { *queued.entry(*id).or_default() += 1; }
        let (mut records, mut holding) = (0, 0);
        for (slot, r) in self.recs.iter().enumerate().filter_map(|(s, r)| r.as_ref().map(|r| (s, r))) {
            records += 1;
            holding += u64::from(r.held == Held::Storage);
            assert_eq!(self.slot_of.get(&r.id), Some(&(slot as u32)));
            assert_eq!(queued.get(&r.id).copied().unwrap_or(0), u32::from(r.queued), "id {} queued", r.id);
            assert!(!(r.live() && r.stale) || r.queued, "id {} is named and may be stale, but not queued", r.id);
            for (i, m) in r.made.iter().enumerate() {
                let (page, p) = (r.maps[i / PARTS], i % PARTS);
                if page == NO_PAGE { continue; }
                let pg = &self.pages[page as usize];
                assert_eq!(pg.users.iter().filter(|u| **u == (slot as u32, (i / PARTS) as u32)).count(), 1);
                let fresh = *m == (Made { page, ver: pg.ver[p] });
                if r.held == Held::Storage && fresh { assert!(pg.armed >> p & 1 != 0, "R4: id {} part {i}", r.id); }
                let waits = self.edits.contains_key(&(r.shape.va / GRANULE + (i / PARTS) as u64));   // for `map`
                if r.live() && !r.stale && r.shape.part_mips[i] & r.want != 0 && !r.owned_left && !waits {
                    assert!(fresh && r.held == Held::Storage, "R1: id {} part {i} is out of date and unmarked", r.id);
                }
            }
        }
        assert_eq!((records, holding), (self.stats.records, self.stats.holding));
    }
}
