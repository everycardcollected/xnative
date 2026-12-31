//! texmem shared: the core used by many threads at once, and the order in which its decisions reach the host.
//!
//! `turn` is held over plan + protect, and over release. `state` guards the core and is never held over a host call, so the
//! fault handler, which only takes `state`, cannot wait for a host call.
//!
//! Why this order is right:
//!   * Protect before convert. The plan records version v, then the part is protected, then the conversion is queued. A write
//!     before the protection lands before the conversion reads the bytes. A write after it faults and moves the version.
//!   * Another planner may find the part armed only after the protection is in place, because planners take turns.
//!   * A submitter can find a texture up to date because another thread planned it a moment ago. It must not submit before
//!     that thread has queued the conversion. So each planner that will queue work itself takes a number before it plans, and
//!     `sync` returns when every number before its own is done. The thread that applies page edits runs in the GPU order already: it takes
//!     no number and never waits, so it cannot be part of a deadlock.
//!   * Storage goes back only when the host has nothing in hand for it. The core counts what each plan planned (`busy`) until
//!     the host has it, so the release needs to wait for nobody.
//!   * Storage of single mips goes back with `turn` held as well: a conversion into them is planned, and queued, after that.
//!   * An export is known to be queued only after the host queued it. Until then other planners ask for it themselves.
use super::core::levels::{Frame, Sums};
use super::core::{Arm, Behind, Export, Free, GRANULE, MayStore, PART, Plan, Range, Shape, Stats, TexMem, Writer};
use std::collections::BTreeSet;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering::Relaxed};
use super::lock::{Held, Lock};
use std::sync::{Condvar, Mutex};
use std::time::Instant;

/// What the owner needs done. See include/xn_tm.h for the promises of each call.
pub trait Host {
    /// Called with `state` held.
    fn page_at(&self, va: u64) -> u32;
    fn protect(&self, arm: &[Arm]);
    fn export(&self, spans: &[Export]);
    fn convert(&self, ranges: &[Range], why: u32, user: usize);
    fn release(&self, f: Free) -> bool;
    fn drop_parts(&self, ranges: &[Range]);
}

/// `why` of a sync before a submit: it leaves no named copy for later, whatever the budget.
pub const SUBMIT: u32 = 1;

/// Textures that `levels` looks at with `state` held once.
pub const LOOKS: usize = 64;

#[derive(Default)]
struct Turns { next: u64, open: BTreeSet<u64> }

/// Where the time of a sync goes, see XnTmTimes in include/xn_tm.h.
#[derive(Clone, Copy)]
enum Step { Turn, State, Plan, Protect, Convert, Earlier }
pub const STEPS: usize = 6;
#[derive(Default)]
pub struct Times { on: AtomicBool, n: [AtomicU64; 2], ns: [[AtomicU64; STEPS]; 2], max: [[AtomicU64; STEPS]; 2] }
pub type TimesNow = ([u64; 2], [[u64; STEPS]; 2], [[u64; STEPS]; 2]);
impl Times {
    pub fn turn_on(&self) { self.on.store(true, Relaxed); }
    /// The longest ones start anew.
    pub fn take(&self) -> TimesNow {
        (self.n.each_ref().map(|x| x.load(Relaxed)), self.ns.each_ref().map(|k| k.each_ref().map(|x| x.load(Relaxed))),
         self.max.each_ref().map(|k| k.each_ref().map(|x| x.swap(0, Relaxed))))
    }
    fn start(&self, submit: bool) -> Watch<'_> {
        let on = self.on.load(Relaxed);
        let kind = usize::from(!submit);
        if on { self.n[kind].fetch_add(1, Relaxed); }
        Watch { times: self, kind, last: on.then(Instant::now) }
    }
}
/// Runs through one sync; `end` ends a step and starts the next.
struct Watch<'a> { times: &'a Times, kind: usize, last: Option<Instant> }
impl Watch<'_> {
    fn end(&mut self, step: Step) {
        let Some(t) = self.last else { return };
        let now = Instant::now();
        let ns = now.duration_since(t).as_nanos() as u64;
        self.times.ns[self.kind][step as usize].fetch_add(ns, Relaxed);
        self.times.max[self.kind][step as usize].fetch_max(ns, Relaxed);
        self.last = Some(now);
    }
}

const TURN: u32 = 3;    // XN_LK_TMTURN, XN_LK_TMSTATE of xn_lockmeter.h
const STATE: u32 = 4;
pub struct Shared<K, H> {
    pub times: Times,
    pub host: H,
    turn: Lock<Plan>,
    state: Lock<TexMem<K>>,
    queued: Mutex<Turns>,
    moved: Condvar,
}

impl<K: PartialEq, H: Host> Shared<K, H> {
    pub fn new(host: H) -> Self {
        Shared { times: Times::default(), host, turn: Lock::new(TURN, Plan::default()), state: Lock::new(STATE, TexMem::new()),
                 queued: Mutex::new(Turns::default()), moved: Condvar::new() }
    }
    #[track_caller]
    pub fn core(&self) -> Held<'_, TexMem<K>> { self.state.take() }

    /// The texture with this kind at this address, made if there is none: (id, its handle, made). Id 0: no ids are left.
    pub fn add(&self, shape: Shape, kind: K, handle: u32) -> (u32, u32, bool) {
        let mut c = self.core();
        if let Some((id, h)) = c.find(shape.va, &kind) { return (id, h, false); }
        if !c.ids_left() { return (0, 0, false); }
        (c.add(shape, kind, handle, |va| self.host.page_at(va)), handle, true)
    }

    /// A write is about to land on a part this owner protected. Every armed part it covers may be written from now on.
    pub fn touch(&self, page: u32, part: u32) -> u32 {
        let bit = 1u8 << (part & 3);
        self.core().wrote(page, bit, Writer::Cpu, 0);
        u32::from(bit)
    }

    /// A GPU write to bytes [va, va + bytes) of guest memory has been queued. `at`: the host's position after it.
    pub fn wrote_span(&self, va: u64, bytes: u64, by: Writer, at: u64) {
        if bytes == 0 { return; }
        let mut c = self.core();
        for g in va / GRANULE..=(va + bytes - 1) / GRANULE {
            let (lo, hi) = (va.max(g * GRANULE) - g * GRANULE, (va + bytes).min((g + 1) * GRANULE) - g * GRANULE);
            let parts = (lo / PART..=(hi - 1) / PART).fold(0, |m, p| m | 1 << p);
            // Pages no texture uses count too: one made later, or mapped there before the write lands, must find out.
            for page in std::iter::once(self.host.page_at(g * GRANULE)).chain(c.pages_to_come(g * GRANULE)) { c.wrote_bytes(page, parts, lo, hi, by, at); }
        }
    }

    /// See `TexMem::lacking`, for guest bytes [va, va + bytes).
    pub fn lacking(&self, va: u64, bytes: u64) -> Vec<u32> {
        let mut out = Vec::new();
        if bytes == 0 { return out; }
        let c = self.core();
        for g in va / GRANULE..=(va + bytes - 1) / GRANULE {
            c.lacking(self.host.page_at(g * GRANULE), va.max(g * GRANULE) - g * GRANULE, (va + bytes).min((g + 1) * GRANULE) - g * GRANULE, &mut out);
        }
        out
    }

    /// See `TexMem::may_store`. Ok: the token; Err: how many conversions there are, more than `cap`.
    pub fn may_store(&self, what: &[MayStore], cap: usize, out: &mut Vec<Behind>) -> Result<u64, usize> {
        self.core().may_store(what, cap, |va| self.host.page_at(va), out).ok_or(out.len())
    }

    fn plan(&self, f: impl FnOnce(&mut TexMem<K>, &mut Plan), numbered: bool, w: &mut Watch) -> (Plan, u64) {
        let mut buf = self.turn.take();
        w.end(Step::Turn);
        let mut p = std::mem::take(&mut *buf);
        p.clear();
        let n = if numbered {
            let mut q = self.queued.lock().unwrap();
            q.next += 1;
            let n = q.next;
            q.open.insert(n);
            n
        } else { 0 };
        let mut c = self.core();
        w.end(Step::State);
        f(&mut c, &mut p);
        drop(c);
        w.end(Step::Plan);
        if !p.arm.is_empty() { self.host.protect(&p.arm); }
        w.end(Step::Protect);
        (p, n)
    }
    /// Returns when every planner that has a number by now has handed its conversions over: what the core says is up to date
    /// at the time of the call is up to date in work queued after it.
    pub fn settle(&self) {
        let q = self.queued.lock().unwrap();
        let last = q.next;
        drop(self.moved.wait_while(q, |q| q.open.first().is_some_and(|&f| f <= last)).unwrap());
    }
    fn hand_over(&self, p: &Plan, why: u32, user: usize, w: &mut Watch) {
        if !p.exports.is_empty() { self.host.export(&p.exports); self.core().exported(&p.exports); }
        if !p.ranges.is_empty() { self.host.convert(&p.ranges, why, user); self.core().handed(&p.ranges); }
        w.end(Step::Convert);
    }
    fn put_back(&self, p: Plan) {
        // Keep the larger buffers for the next plan.
        if let Some(mut buf) = self.turn.try_take() { if buf.ranges.capacity() < p.ranges.capacity() { *buf = p; } }
    }

    /// Every named copy, or only `one`, is up to date in the work queued after this returns.
    pub fn sync(&self, one: Option<u32>, why: u32, max_bytes: u64, user: usize) {
        let max_bytes = if why == SUBMIT { u64::MAX } else { max_bytes };
        let mut w = self.times.start(why == SUBMIT);
        let (p, n) = self.plan(|c, p| match one { Some(id) => c.plan_one(id, false, p), None => c.plan(max_bytes, p) }, true, &mut w);
        self.hand_over(&p, why, user, &mut w);
        let mut q = self.queued.lock().unwrap();
        if q.open.remove(&n) { self.moved.notify_all(); }
        while q.open.first().is_some_and(|&f| f < n) { q = self.moved.wait(q).unwrap(); }
        drop(q);
        w.end(Step::Earlier);
        self.put_back(p);
    }

    /// Runs on the thread that applies page edits, at the edit's place in the GPU order.
    /// `executed`: the queue position of the last work item that is completely executed.
    pub fn mapped(&self, va: u64, pages: &[u32], executed: u64, why: u32, user: usize) {
        let mut drops = Vec::new();
        let mut w = self.times.start(false);
        let (p, _) = self.plan(|c, p| {
            let hit = c.map(va, pages, executed);
            c.take_drops(&mut drops);
            p.edit = Some(executed);
            for id in hit { c.plan_one(id, true, p); }
        }, false, &mut w);
        if !drops.is_empty() { self.host.drop_parts(&drops); self.core().handed(&drops); }
        self.hand_over(&p, why, user, &mut w);
        self.put_back(p);
    }

    /// `mapped` for page edits that are all applied already, in the order of the list: every edit is entered first, then the
    /// textures under them are planned and converted once. Edits ahead of the first one with a texture need no planner's turn.
    pub fn mapped_run(&self, edits: &[(u64, &[u32])], executed: u64, why: u32, user: usize) {
        let first = {
            let mut c = self.core();
            let first = edits.iter().position(|&(va, pages)| c.any_at(va, pages.len())).unwrap_or(edits.len());
            for &(va, pages) in &edits[..first] { c.map(va, pages, executed); }
            first
        };
        // A texture added from here on takes its pages from the host, where all these edits are visible.
        let rest = &edits[first..];
        if rest.is_empty() { return; }
        let mut drops = Vec::new();
        let mut w = self.times.start(false);
        let (p, _) = self.plan(|c, p| {
            let mut hit = Vec::new();
            for &(va, pages) in rest { hit.append(&mut c.map(va, pages, executed)); }
            hit.sort_unstable();
            hit.dedup();
            c.take_drops(&mut drops);
            p.edit = Some(executed);
            for id in hit { c.plan_one(id, true, p); }
        }, false, &mut w);
        if !drops.is_empty() { self.host.drop_parts(&drops); self.core().handed(&drops); }
        self.hand_over(&p, why, user, &mut w);
        self.put_back(p);
    }

    /// Give back the storage of copies nothing names, then of mips nothing names. Holding `turn` keeps a planner from planning
    /// a conversion into a copy between the core's decision and the host's release. Returns how many copies were offered; 0 =
    /// there is none left.
    pub fn collect(&self, max: usize, executed: u64) -> u32 {
        let _turn = self.turn.take();
        let mut free = Vec::new();
        self.core().take_free(max, executed, &mut free);
        for &f in &free {
            // The core forgets the storage first: a copy named from here on is planned as empty and converted again.
            if !self.core().freed(f.id) { continue; }
            if !self.host.release(f) { self.core().not_freed(f.id); }
        }
        if !free.is_empty() { return free.len() as u32; }
        let mut parts = Vec::new();
        let n = self.core().take_mips(max, executed, &mut parts);
        if !parts.is_empty() { self.host.drop_parts(&parts); self.core().handed(&parts); }
        n as u32
    }
    /// Once per frame, by one thread: works off what changed, some at a time, so that nobody waits long for `state`.
    pub fn levels(&self) -> (Sums, Frame) {
        let changed = self.core().changed_levels();
        for some in changed.chunks(LOOKS) { self.core().look_at(some); }
        self.core().level_counts()
    }
    pub fn stats(&self) -> Stats { self.core().stats() }
}
