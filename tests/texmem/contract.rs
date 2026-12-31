//! What the game may do to texture memory, and what it may see.
//!
//! A test is a script of game events run through `World`. `World` keeps its own plain copy of guest memory and checks every
//! value the system under test returns, so a system never says what is right. Judged are only:
//! 1. the bytes the GPU and the CPU read,
//! 2. the memory the system holds (`Work::held`), checked at every `advance`,
//! 3. the work it does (`Work::converted`, `Work::blocked`), checked at every `advance`.
//! Nothing here names twins, states, censuses or timers.
//!
//! Units: a page is 64 KiB (the unit of mapping), a part 16 KiB (the unit limits are rounded to), a cell 256 bytes. Every
//! cell holds one u32 that stands for its bytes. Tiling is out of scope: cell i of a mip is cell i of its guest range.
//! Conversion is `texel`: a copy made for one format is wrong for another.
#![allow(dead_code)]   // a system uses what it needs
use std::collections::{BTreeMap, BTreeSet, HashMap};

pub const PAGE: u64 = 64 << 10;
pub const PART: u64 = 16 << 10;
pub const CELL: u64 = 256;
/// A texture no descriptor names any more may be held for this many `advance`s: two scans must agree, then the GPU ends.
pub const DROP_FRAMES: u64 = 3;

pub type Page = u32;
pub type Slot = u32;
pub type Ticket = u64;

/// What a shader reads through a view of `format` from a cell holding `val`.
pub fn texel(val: u32, format: u32) -> u32 { val.wrapping_mul(0x9E37_79B1).rotate_left(format % 31) ^ format }

/// Descriptor words: an address, a format and the mips' ranges. Not a reference to a resource object: a descriptor stays
/// usable after its resource was released, for as long as its memory means something.
#[derive(Clone, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct View {
    pub va: u64,
    pub format: u32,
    /// (offset, bytes) of every mip of the texture, largest first; multiples of CELL.
    pub mips: Vec<(u64, u64)>,
    /// The mips this descriptor lets a shader reach: first, count.
    pub first: u32,
    pub count: u32,
}
/// One mip of one texture: (address, format, bytes, which texture). Two textures whose mips overlap are two copies.
pub type Key = (u64, u32, u64, u64);
impl View {
    pub fn key(&self, mip: u32) -> Key {
        let (off, bytes) = self.mips[mip as usize];
        let tex = self.mips.iter().fold(self.va, |h, m| (h ^ m.0 ^ m.1 << 32).wrapping_mul(0x9E37_79B9_7F4A_7C15).rotate_left(29));
        (self.va + off, self.format, bytes, tex)
    }
    /// (address, bytes)
    pub fn range(&self, mip: u32) -> (u64, u64) { let k = self.key(mip); (k.0, k.2) }
    pub fn reaches(&self, mip: u32) -> bool { mip >= self.first && mip < self.first + self.count }
    pub fn keys(&self) -> impl Iterator<Item = Key> + '_ { (self.first..self.first + self.count).map(|m| self.key(m)) }
}

/// GPU work of a script, in queue order (one queue). Slots are resolved when the ticket is submitted: changing a slot later
/// does not change what the ticket reads, so whatever it reads must stay until it ends.
#[derive(Clone, Debug, PartialEq)]
pub enum GpuOp {
    /// A shader samples a whole mip through a heap slot.
    Sample { slot: Slot, mip: u32 },
    /// rw: a shader writes a whole mip through a heap slot (UAV).
    Store { slot: Slot, mip: u32, val: u32 },
    /// rw: render target, clear or copy destination.
    Target { view: View, mip: u32, val: u32 },
    /// Buffer access by address, which may hit a texture's memory.
    ReadRaw { va: u64, bytes: u64 },
    WriteRaw { va: u64, bytes: u64, val: u32 },
    /// A mapping edit that takes effect at this place in the queue.
    Map { va: u64, pages: Vec<Option<Page>> },
}

/// What a host knows about a ticket at submit; `at` = the op's place in the ticket. Heap accesses are absent: the heap is
/// bindless.
#[derive(Clone, Debug)]
pub struct Known { pub at: usize, pub what: KnownOp }
#[derive(Clone, Debug)]
pub enum KnownOp {
    Target { view: View, mip: u32 },
    WriteRaw { va: u64, bytes: u64 },
    Map { va: u64, pages: Vec<Option<Page>> },
}

/// `GpuOp` as the GPU runs it.
#[derive(Clone, Debug)]
pub enum RunOp {
    Sample { view: View, mip: u32 },
    Store { view: View, mip: u32, val: u32 },
    Target { view: View, mip: u32, val: u32 },
    ReadRaw { va: u64, bytes: u64 },
    WriteRaw { va: u64, bytes: u64, val: u32 },
    Map { va: u64, pages: Vec<Option<Page>> },
}

/// Work since the last `advance`, and the memory held now.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct Work {
    /// Guest bytes converted into host copies.
    pub converted: u64,
    pub allocated: u64,
    pub freed: u64,
    /// Calls that made a guest thread wait (for the GPU, for residency, for a lock held across either). Self-reported.
    pub blocked: u32,
    /// Bytes of host copies held now, those waiting to be freed included.
    pub held: u64,
}

pub trait MemSystem {
    // CPU timeline
    /// The mapping of the pages from `va` on changes now (None = unmap). A page may be mapped at several addresses.
    fn map(&mut self, va: u64, pages: &[Option<Page>]);
    fn cpu_write(&mut self, va: u64, bytes: u64, val: u32);
    /// One value per cell.
    fn cpu_read(&mut self, va: u64, bytes: u64) -> Vec<u32>;

    // descriptors
    // The title may also copy descriptor words with a plain memcpy, which calls nothing. Copied from another heap slot they
    // must work at once (while that slot stands), from anywhere else after the next `advance`.
    /// CreateShaderResourceView / CreateUnorderedAccessView into a slot.
    fn write_desc(&mut self, slot: Slot, view: &View);
    /// CopyDescriptors.
    fn copy_desc(&mut self, dst: Slot, src: Slot);
    /// Null descriptor.
    fn clear_desc(&mut self, slot: Slot);

    // GPU timeline
    fn submit(&mut self, t: Ticket, known: &[Known]);
    /// The GPU starts / finishes ticket `t`; tickets do both in order. `gpu_end` runs the ops and returns one Vec per
    /// `Sample` / `ReadRaw`, in order.
    ///
    /// Rule: `gpu_end` may look up copies the system already has. It may convert only what the system decided at `submit`
    /// (conversions encoded into the ticket: they read memory when the GPU reaches them), or after a `Map` in the ticket.
    /// It must not take the views in `ops` as a hint of what to convert: a host never learns them.
    fn gpu_start(&mut self, _t: Ticket) {}
    fn gpu_end(&mut self, t: Ticket, ops: &[RunOp]) -> Vec<Vec<u32>>;

    /// Frame boundary (present). `heap` = every descriptor heap, CPU-only ones included. This is the only scan.
    fn advance(&mut self, heap: &BTreeMap<Slot, View>) -> Work;
}

struct InFlight {
    t: Ticket,
    ops: Vec<RunOp>,
    /// Every mip the heap named at submit, as far as a system can know.
    named: Vec<Key>,
    /// Older values of cells the CPU changed while this ticket was in flight: the game raced, so either value is right.
    /// None: the cell was unmapped, so anything is.
    raced: HashMap<u64, Vec<Option<u32>>>,
    /// Cells the CPU mapped away from under this ticket: page cell -> the addresses that showed it. The ticket may still go
    /// through the old mapping, so what is written to that page meanwhile is right too, as well as what it held at the edit.
    before: HashMap<(Page, u64), Vec<u64>>,
    /// The frame it was submitted in.
    frame: u64,
}

/// Why a memcpied slot may not be sampled yet.
#[derive(Copy, Clone, PartialEq)]
enum Fresh { Copy(Slot), Foreign }

/// Runs a script against one system and checks it.
pub struct World {
    pub sys: Box<dyn MemSystem>,
    map: BTreeMap<u64, Page>,             // page-aligned va -> page
    mem: HashMap<(Page, u64), u32>,       // (page, cell in page) -> value; absent = 0
    pub heap: BTreeMap<Slot, View>,
    fresh: HashMap<Slot, Fresh>,
    /// Every view the title ever created.
    made: BTreeSet<View>,
    /// Mips a memcpy took out of the heap since the last scan: the system cannot know that yet.
    hidden: BTreeSet<Key>,
    flying: Vec<InFlight>,
    next: Ticket,
    pub frame: u64,
    /// Mips a shader could reach, and the last frame it could, for the memory and work limits.
    reach: BTreeMap<Key, u64>,
    /// Mips named again after they were dropped, and the newest ticket then: until it ends, the old storage may still be held
    /// next to a new one.
    twice: BTreeMap<Key, Ticket>,
    /// Bytes the system may have converted so far, and did.
    budget: u64,
    converted: u64,
    /// `held` may exceed what is reachable by this much.
    pub slack: u64,
    /// One entry per `advance`.
    pub log: Vec<Work>,
    pub errors: Vec<String>,
}

fn round(lo: u64, hi: u64) -> (u64, u64) { (lo & !(PART - 1), (hi + PART - 1) & !(PART - 1)) }
fn cells(va: u64, bytes: u64) -> impl Iterator<Item = u64> {
    assert!(va % CELL == 0 && bytes % CELL == 0 && bytes > 0, "not cell aligned: {va:#x}+{bytes:#x}");
    (0..bytes / CELL).map(move |i| va + i * CELL)
}
/// [va, va + bytes) cut at page boundaries.
fn pieces(va: u64, bytes: u64) -> Vec<(u64, u64)> {
    let (mut at, end, mut out) = (va, va + bytes, Vec::new());
    while at < end {
        let to = end.min((at & !(PAGE - 1)) + PAGE);
        out.push((at, to));
        at = to;
    }
    out
}

impl World {
    pub fn new(sys: Box<dyn MemSystem>) -> Self {
        World { sys, map: BTreeMap::new(), mem: HashMap::new(), heap: BTreeMap::new(), fresh: HashMap::new(), made: BTreeSet::new(), hidden: BTreeSet::new(), flying: Vec::new(),
                next: 1, frame: 0, reach: BTreeMap::new(), twice: BTreeMap::new(), budget: 0, converted: 0, slack: 0, log: Vec::new(), errors: Vec::new() }
    }

    // guest memory
    pub fn page_at(&self, va: u64) -> Option<Page> { self.map.get(&(va & !(PAGE - 1))).copied() }
    fn cell(&self, va: u64) -> Option<(Page, u64)> { self.page_at(va).map(|p| (p, va % PAGE / CELL)) }
    /// None: unmapped, any value is right.
    fn value(&self, va: u64) -> Option<u32> { self.cell(va).map(|k| self.mem.get(&k).copied().unwrap_or(0)) }
    fn any_mapped(&self, k: &Key) -> bool { self.map.range(k.0 & !(PAGE - 1)..k.0 + k.2).next().is_some() }
    /// Every mapped address range of the memory at [va, va + bytes).
    fn aliases(&self, va: u64, bytes: u64) -> Vec<(u64, u64)> {
        let mut out = Vec::new();
        for (lo, hi) in pieces(va, bytes) {
            let Some(p) = self.page_at(lo) else { continue };
            for (&base, _) in self.map.iter().filter(|&(_, &q)| q == p) { out.push((base + lo % PAGE, base + lo % PAGE + (hi - lo))); }
        }
        out
    }
    fn put(&mut self, va: u64, bytes: u64, val: u32) {
        for v in cells(va, bytes) {
            let Some(k) = self.cell(v) else { continue };
            self.mem.insert(k, val);
            for f in &mut self.flying {
                for &at in f.before.get(&k).into_iter().flatten() { f.raced.entry(at).or_default().push(Some(val)); }
            }
        }
    }
    fn set_map(&mut self, va: u64, pages: &[Option<Page>]) {
        assert!(va % PAGE == 0);
        for (i, p) in pages.iter().enumerate() {
            let at = va + i as u64 * PAGE;
            match p { Some(p) => { self.map.insert(at, *p); } None => { self.map.remove(&at); } }
        }
    }
    /// The bytes at these addresses are about to change under work in flight.
    fn race(&mut self, ranges: &[(u64, u64)]) {
        if self.flying.is_empty() { return; }
        let old: Vec<(u64, Option<u32>)> = ranges.iter().flat_map(|&(lo, hi)| cells(lo, hi - lo))
            .map(|v| (v, self.value(v))).collect();
        for f in &mut self.flying {
            for &(v, x) in &old { f.raced.entry(v).or_default().push(x); }
        }
    }

    // limits
    /// These addresses hold new bytes: every reachable mip with bytes in the same parts may be converted again there.
    fn allow(&mut self, ranges: &[(u64, u64)]) {
        for &(lo, hi) in ranges {
            let (rlo, rhi) = round(lo, hi);
            for k in self.reach.keys() {
                let (klo, khi) = round(k.0, k.0 + k.2);
                if klo < rhi && rlo < khi { self.budget += khi.min(rhi) - klo.max(rlo); }
            }
        }
    }
    /// A slot is about to hold `v`: mips no slot names yet may be converted.
    fn name(&mut self, v: &View) {
        for k in v.keys() {
            if !self.heap.values().any(|o| o.keys().any(|x| x == k)) {
                let (lo, hi) = round(k.0, k.0 + k.2);
                self.budget += hi - lo;
            }
            let last = self.reach.insert(k, self.frame);
            if last.is_some_and(|l| l < self.frame) && let Some(f) = self.flying.last() { self.twice.insert(k, f.t); }
        }
    }
    /// A slot is about to lose its words.
    fn unname(&mut self, slot: Slot) {
        if let Some(v) = self.heap.get(&slot) {
            for k in v.keys() { self.reach.insert(k, self.frame); }
        }
        self.fresh.remove(&slot);
        // A memcpied copy of this slot now stands alone, unseen until the next scan.
        for f in self.fresh.values_mut() { if *f == Fresh::Copy(slot) { *f = Fresh::Foreign; } }
    }
    /// Bytes a shader could reach within the last DROP_FRAMES frames, or that wait for work submitted by then, in whole parts.
    pub fn reachable(&self) -> u64 {
        self.reach.keys().chain(self.twice.keys()).map(|k| { let (lo, hi) = round(k.0, k.0 + k.2); hi - lo }).sum()
    }

    // CPU events
    pub fn map(&mut self, va: u64, pages: &[Option<Page>]) {
        let r = [(va, va + pages.len() as u64 * PAGE)];
        self.race(&r);
        let old: Vec<(u64, (Page, u64))> = cells(r[0].0, r[0].1 - r[0].0).filter_map(|v| Some((v, self.cell(v)?))).collect();
        for f in &mut self.flying { for &(v, k) in &old { f.before.entry(k).or_default().push(v); } }
        self.set_map(va, pages);
        self.allow(&r);
        self.sys.map(va, pages);
    }
    pub fn map_run(&mut self, va: u64, first: Page, n: u32) {
        let p: Vec<Option<Page>> = (first..first + n).map(Some).collect();
        self.map(va, &p);
    }
    pub fn unmap(&mut self, va: u64, n: u32) { self.map(va, &vec![None; n as usize]); }
    pub fn cpu_write(&mut self, va: u64, bytes: u64, val: u32) {
        assert!(pieces(va, bytes).iter().all(|p| self.page_at(p.0).is_some()), "the script writes unmapped memory");
        let r = self.aliases(va, bytes);
        self.race(&r);
        self.put(va, bytes, val);
        self.allow(&r);
        self.sys.cpu_write(va, bytes, val);
    }
    /// The script must not read what work in flight still writes.
    pub fn cpu_read(&mut self, va: u64, bytes: u64) {
        let got = self.sys.cpu_read(va, bytes);
        self.check("cpu read", va, bytes, None, &got, None);
    }

    // descriptors
    pub fn write_desc(&mut self, slot: Slot, view: &View) {
        self.unname(slot);
        self.name(view);
        self.heap.insert(slot, view.clone());
        self.made.insert(view.clone());
        self.sys.write_desc(slot, view);
    }
    pub fn copy_desc(&mut self, dst: Slot, src: Slot) {
        assert!(!self.fresh.contains_key(&src), "the script copies a slot the system has not seen");
        let v = self.heap[&src].clone();
        self.unname(dst);
        self.name(&v);
        self.heap.insert(dst, v);
        self.sys.copy_desc(dst, src);
    }
    pub fn clear_desc(&mut self, slot: Slot) {
        self.unname(slot);
        self.heap.remove(&slot);
        self.sys.clear_desc(slot);
    }
    fn hide(&mut self, slot: Slot) { if let Some(v) = self.heap.get(&slot) { self.hidden.extend(v.keys()); } }
    /// memcpy from another slot. No call reaches the system.
    pub fn memcpy_desc(&mut self, dst: Slot, src: Slot) {
        assert!(dst != src);
        let v = self.heap[&src].clone();
        let f = self.fresh.get(&src).copied().unwrap_or(Fresh::Copy(src));
        self.hide(dst);
        self.unname(dst);
        self.name(&v);
        self.heap.insert(dst, v);
        self.fresh.insert(dst, f);
    }
    /// memcpy of words the title kept outside every heap.
    /// The words name a row of the view table, which only creating the view hands out: the title cannot make them up.
    pub fn made(&self, view: &View) -> bool { self.made.contains(view) }
    pub fn memcpy_words(&mut self, dst: Slot, words: &View) {
        assert!(self.made(words), "the script uses descriptor words no call ever returned");
        self.hide(dst);
        self.unname(dst);
        self.name(words);
        self.heap.insert(dst, words.clone());
        self.fresh.insert(dst, Fresh::Foreign);
    }
    /// Written by memcpy since the last scan.
    pub fn unseen(&self, slot: Slot) -> bool { self.fresh.contains_key(&slot) }
    pub fn usable(&self, slot: Slot, mip: u32) -> bool {
        self.heap.get(&slot).is_some_and(|v| v.reaches(mip)) && self.fresh.get(&slot) != Some(&Fresh::Foreign)
    }

    // GPU
    pub fn in_flight(&self) -> usize { self.flying.len() }
    pub fn oldest(&self) -> Option<Ticket> { self.flying.first().map(|f| f.t) }
    /// Does work in flight write the memory at, or map, [va, va + bytes)?
    pub fn gpu_owns(&self, va: u64, bytes: u64) -> bool {
        let pages: BTreeSet<Page> = pieces(va, bytes).iter().filter_map(|p| self.page_at(p.0)).collect();
        self.flying.iter().flat_map(|f| &f.ops).any(|op| {
            let (lo, n) = match op {
                RunOp::Map { va, pages } => (*va, pages.len() as u64 * PAGE),
                RunOp::WriteRaw { va, bytes, .. } => (*va, *bytes),
                RunOp::Store { view, mip, .. } | RunOp::Target { view, mip, .. } => { let k = view.key(*mip); (k.0, k.2) }
                _ => return false,
            };
            pieces(lo, n).iter().any(|p| (p.0 & !(PAGE - 1)) < va + bytes && va < (p.0 & !(PAGE - 1)) + PAGE
                                         || self.page_at(p.0).is_some_and(|q| pages.contains(&q)))
        })
    }
    pub fn submit(&mut self, ops: &[GpuOp]) -> Ticket {
        let t = self.next;
        self.next += 1;
        let run: Vec<RunOp> = ops.iter().map(|o| match o.clone() {
            GpuOp::Sample { slot, mip } => {
                assert!(self.usable(slot, mip), "the script samples slot {slot} mip {mip}, which it may not");
                RunOp::Sample { view: self.heap[&slot].clone(), mip }
            }
            GpuOp::Store { slot, mip, val } => {
                assert!(self.usable(slot, mip), "the script writes slot {slot} mip {mip}, which it may not");
                RunOp::Store { view: self.heap[&slot].clone(), mip, val }
            }
            GpuOp::Target { view, mip, val } => RunOp::Target { view, mip, val },
            GpuOp::ReadRaw { va, bytes } => RunOp::ReadRaw { va, bytes },
            GpuOp::WriteRaw { va, bytes, val } => RunOp::WriteRaw { va, bytes, val },
            GpuOp::Map { va, pages } => RunOp::Map { va, pages },
        }).collect();
        let known: Vec<Known> = run.iter().enumerate().filter_map(|(at, o)| {
            let what = match o.clone() {
                RunOp::Target { view, mip, .. } => KnownOp::Target { view, mip },
                RunOp::WriteRaw { va, bytes, .. } => KnownOp::WriteRaw { va, bytes },
                RunOp::Map { va, pages } => KnownOp::Map { va, pages },
                _ => return None,
            };
            Some(Known { at, what })
        }).collect();
        let named: BTreeSet<Key> = self.heap.values().flat_map(|v| v.keys()).chain(self.hidden.iter().copied()).collect();
        self.flying.push(InFlight { t, ops: run, named: named.into_iter().collect(), raced: HashMap::new(), before: HashMap::new(), frame: self.frame });
        self.sys.submit(t, &known);
        t
    }
    pub fn gpu_start(&mut self, t: Ticket) { self.sys.gpu_start(t); }
    pub fn gpu_end(&mut self, t: Ticket) {
        assert!(self.oldest() == Some(t), "tickets end in order");
        let ops = self.flying[0].ops.clone();
        for k in std::mem::take(&mut self.flying[0].named) { self.reach.insert(k, self.frame); }
        let got = self.sys.gpu_end(t, &ops);
        let mut got = got.into_iter();
        for op in &ops {
            match op {
                RunOp::Sample { view, mip } => {
                    let (va, format, bytes, _) = view.key(*mip);
                    let g = got.next().unwrap_or_default();
                    self.check(&format!("ticket {t}: sample of {va:#x} format {format} mip {mip}"), va, bytes, Some(format), &g, Some(&self.flying[0].raced.clone()));
                }
                RunOp::ReadRaw { va, bytes } => {
                    let g = got.next().unwrap_or_default();
                    self.check(&format!("ticket {t}: raw read"), *va, *bytes, None, &g, Some(&self.flying[0].raced.clone()));
                }
                RunOp::Store { view, mip, val } | RunOp::Target { view, mip, val } => {
                    let k = view.key(*mip);
                    self.gpu_put(k.0, k.2, *val);
                }
                RunOp::WriteRaw { va, bytes, val } => self.gpu_put(*va, *bytes, *val),
                RunOp::Map { va, pages } => {
                    self.set_map(*va, pages);
                    self.allow(&[(*va, *va + pages.len() as u64 * PAGE)]);
                }
            }
        }
        self.flying.remove(0);
    }
    fn gpu_put(&mut self, va: u64, bytes: u64, val: u32) {
        self.put(va, bytes, val);
        let r = self.aliases(va, bytes);
        self.allow(&r);
        // Work that still goes through a mapping the CPU took away may read the write there (`before`). That takes a
        // conversion, so it has a reason while such work is in flight, and none after that (ConvertsForPageMovedAway).
        let parts: BTreeSet<u64> = cells(va, bytes).filter_map(|v| self.cell(v))
            .flat_map(|k| self.flying.iter().filter_map(move |f| f.before.get(&k))).flatten().map(|at| at & !(PART - 1)).collect();
        let old: Vec<(u64, u64)> = parts.into_iter().filter(|p| !r.iter().any(|x| x.0 < p + PART && *p < x.1)).map(|p| (p, p + PART)).collect();
        self.allow(&old);
    }
    /// Submit and finish everything.
    pub fn run(&mut self, ops: &[GpuOp]) {
        self.submit(ops);
        self.finish_gpu();
    }
    pub fn finish_gpu(&mut self) {
        while let Some(t) = self.oldest() { self.gpu_start(t); self.gpu_end(t); }
    }
    pub fn sample(&mut self, slot: Slot, mip: u32) { self.run(&[GpuOp::Sample { slot, mip }]); }

    // judging
    pub fn advance(&mut self) -> Work {
        self.frame += 1;
        self.fresh.clear();
        self.hidden.clear();
        let mut now: BTreeSet<Key> = self.heap.values().flat_map(|v| v.keys()).filter(|k| self.any_mapped(k)).collect();
        now.extend(self.flying.iter().flat_map(|f| &f.named));
        for k in now { self.reach.insert(k, self.frame); }
        let frame = self.frame;
        // Storage may wait for the work that was in the queue when the system could first drop it.
        let oldest = self.flying.first().map_or(u64::MAX, |f| f.frame);
        self.reach.retain(|_, last| frame - *last < DROP_FRAMES || oldest <= *last + DROP_FRAMES);
        let oldest = self.oldest();
        self.twice.retain(|_, t| oldest.is_some_and(|o| o <= *t));
        let w = self.sys.advance(&self.heap);
        self.converted += w.converted;
        let (reach, allowed) = (self.reachable(), self.slack);
        if w.held > reach + allowed { self.fail(format!("memory: holds {} bytes, {reach} are reachable, {allowed} more allowed", w.held)); }
        if self.converted > self.budget {
            self.fail(format!("work: converted {} bytes so far, {} had a reason", self.converted, self.budget));
            self.converted = self.budget;        // report each excess once
        }
        if w.blocked > 0 { self.fail(format!("stall: {} calls blocked", w.blocked)); }
        self.log.push(w);
        w
    }
    pub fn frames(&mut self, n: u32) { for _ in 0..n { self.advance(); } }
    pub fn fail(&mut self, e: String) { self.errors.push(format!("frame {}: {e}", self.frame)); }
    /// Bytes converted since frame `from`.
    pub fn converted_since(&self, from: u64) -> u64 { self.log[from as usize..].iter().map(|w| w.converted).sum() }

    fn check(&mut self, what: &str, va: u64, bytes: u64, format: Option<u32>, got: &[u32], raced: Option<&HashMap<u64, Vec<Option<u32>>>>) {
        let n = (bytes / CELL) as usize;
        let see = |x: u32| format.map_or(x, |f| texel(x, f));
        let bad = if got.len() != n { Some(format!("{} cells instead of {n}", got.len())) } else {
            cells(va, bytes).zip(got).find_map(|(v, &g)| {
                let want = self.value(v)?;
                let ok = g == see(want) || raced.and_then(|r| r.get(&v)).is_some_and(|o| o.iter().any(|x| x.is_none_or(|x| see(x) == g)));
                (!ok).then(|| format!("wrong bytes at {v:#x}, memory holds {want}"))
            })
        };
        if let Some(b) = bad { self.fail(format!("read: {what}: {b}")); }
    }
    /// The end of a script: work in flight ends, then a few frames pass.
    pub fn finish(mut self) -> Vec<String> {
        self.finish_gpu();
        self.frames(DROP_FRAMES as u32 + 1);
        self.errors
    }
}
