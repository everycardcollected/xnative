//! The simplest system with host copies that meets the contract, and faults to plant in it. It shows that
//! each script can be passed and can fail. It is not a design: it re-checks every named cell at every submit.
use crate::contract::*;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet, VecDeque};

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Fault {
    Sound,
    /// A dropped texture is never freed.
    NeverFrees,
    /// Freeing stops for 900 frames once a quarter of what was freed came back (XNATIVE_SPARSE_DEMAT).
    FreePauses,
    /// A dropped texture is freed although a ticket in flight reads it.
    FreesInFlight,
    /// A dropped texture is kept for 120 frames and converted whenever its memory changes.
    ConvertsDropped,
    /// Everything named is converted at every submit.
    ConvertsAgain,
    /// A copy is refreshed only when a descriptor call names it.
    NeedsDescriptorCall,
    /// An older view is not refreshed while a newer one overlaps it (the superseded rule).
    SkipsOverlapped,
    /// A mapping edit in the queue is not seen.
    ForgetsQueuedMap,
    /// A page the CPU moves under work in flight is not seen: the copy keeps the old page after that work has ended.
    KeepsPageMovedUnderWork,
    /// An address the CPU moved away under work in flight is still converted for every write to its old page, also after that
    /// work has ended. Every value is right; the work is for nothing.
    ConvertsForPageMovedAway,
    /// The first CPU write after a page was mapped is not seen.
    ForgetsWriteAfterMap,
    /// A write is seen only at the address it was made through.
    ForgetsAliases,
    /// A page mapped back where it was before counts as unchanged.
    TrustsReturningPage,
    /// Of several textures in a page, only the first hears of a write.
    ForgetsPageNeighbours,
    /// Raw GPU writes are not seen.
    ForgetsRawWrites,
    /// A texture keeps the mips it was first viewed with.
    KeepsFirstMips,
    /// Mips no view reaches any more are held for as long as any mip of the texture is viewed (`used_mip_mask` only grows).
    MipsOnlyGrow,
    /// Copies are found by address, whatever the format.
    IgnoresFormat,
    /// A mip is converted only once all its pages are mapped.
    NeedsAllPages,
    /// The frame's heap scan is ignored: only descriptor calls count.
    IgnoresScan,
    /// Freeing waits on the caller's thread.
    BlocksOnFree,
    /// A mip that comes back counts as converted where its memory did not change, although its storage was freed.
    TrustsFreed,
    /// When a mip comes back, the whole texture is converted.
    RefillsWhole,
    /// Freeing a mip frees whole parts, also what a mip still in use has there.
    FreesSharedParts,
}
use Fault::*;
pub const FAULTS: &[Fault] = &[
    NeverFrees, FreePauses, FreesInFlight, ConvertsDropped, ConvertsAgain, NeedsDescriptorCall, SkipsOverlapped, ForgetsQueuedMap, KeepsPageMovedUnderWork, ConvertsForPageMovedAway,
    ForgetsWriteAfterMap, ForgetsAliases, TrustsReturningPage, ForgetsPageNeighbours, ForgetsRawWrites, KeepsFirstMips, MipsOnlyGrow,
    IgnoresFormat, NeedsAllPages, IgnoresScan, BlocksOnFree, TrustsFreed, RefillsWhole, FreesSharedParts,
];

/// Where a cell's bytes came from: its page and the number of the last write to it.
type Src = Option<(Page, u64)>;
struct Copy { format: u32, cells: Vec<u32>, src: Vec<Src>, last_ticket: Ticket, dropped: Option<u64> }

pub struct Reference {
    fault: Fault,
    map: BTreeMap<u64, Page>,
    /// The mapping as tracked; differs from `map` only under a fault.
    seen_map: BTreeMap<u64, Page>,
    mem: HashMap<(Page, u64), u32>,
    ver: HashMap<(Page, u64), u64>,
    va_ver: HashMap<u64, u64>,            // ForgetsAliases
    writes: u64,
    /// The heap as tracked by calls and scans, with the time each slot was written.
    heap: BTreeMap<Slot, (View, u64)>,
    copies: BTreeMap<Key, Copy>,
    planned: BTreeMap<Ticket, Vec<Key>>,
    submitted: Ticket,
    ended: Ticket,
    frame: u64,
    work: Work,
    // fault state
    asked: BTreeSet<Key>,
    just_mapped: HashSet<u64>,
    returned: HashSet<u64>,
    last_page: HashMap<u64, Page>,
    moved: HashMap<Page, BTreeSet<u64>>,  // page -> the addresses it was moved away from under work in flight
    first_mips: HashMap<(u64, u32), (u32, u32)>,
    grown: HashMap<(u64, u32), BTreeSet<Key>>,
    freed_keys: BTreeSet<Key>,
    freed_src: HashMap<Key, Vec<Src>>,
    recent: VecDeque<(u64, u64, u64)>,    // frame, freed, came back
    pause_until: u64,
}

impl Reference {
    pub fn new(fault: Fault) -> Self {
        Reference {
            fault, map: BTreeMap::new(), seen_map: BTreeMap::new(), mem: HashMap::new(), ver: HashMap::new(), va_ver: HashMap::new(),
            writes: 0, heap: BTreeMap::new(), copies: BTreeMap::new(), planned: BTreeMap::new(), submitted: 0, ended: 0, frame: 0,
            work: Work::default(), asked: BTreeSet::new(), just_mapped: HashSet::new(), returned: HashSet::new(),
            last_page: HashMap::new(), moved: HashMap::new(), first_mips: HashMap::new(), grown: HashMap::new(), freed_keys: BTreeSet::new(), freed_src: HashMap::new(),
            recent: VecDeque::new(), pause_until: 0,
        }
    }
    fn base(va: u64) -> u64 { va & !(PAGE - 1) }
    fn cell(&self, va: u64) -> Option<(Page, u64)> { self.map.get(&Self::base(va)).map(|&p| (p, va % PAGE / CELL)) }
    fn value(&self, va: u64) -> u32 { self.cell(va).and_then(|k| self.mem.get(&k).copied()).unwrap_or(0) }
    fn src(&self, va: u64) -> Src {
        let p = *self.seen_map.get(&Self::base(va))?;
        let v = if self.fault == ForgetsAliases { self.va_ver.get(&va) } else { self.ver.get(&(p, va % PAGE / CELL)) };
        Some((p, v.copied().unwrap_or(0)))
    }
    fn mapped(&self, k: &Key) -> bool {
        let mut pages = (Self::base(k.0)..k.0 + k.2).step_by(PAGE as usize).map(|v| self.seen_map.contains_key(&v));
        if self.fault == NeedsAllPages { pages.all(|m| m) } else { pages.any(|m| m) }
    }
    fn write(&mut self, va: u64, bytes: u64, val: u32, raw: bool) {
        self.writes += 1;
        let mut skip = HashSet::new();
        if self.fault == ForgetsWriteAfterMap && !raw {
            for b in (Self::base(va)..va + bytes).step_by(PAGE as usize) { if self.just_mapped.remove(&b) { skip.insert(b); } }
        }
        for b in (Self::base(va)..va + bytes).step_by(PAGE as usize) { self.returned.remove(&b); }
        for i in 0..bytes / CELL {
            let v = va + i * CELL;
            let Some(k) = self.cell(v) else { continue };
            self.mem.insert(k, val);
            for at in self.moved.get(&k.0).into_iter().flatten().map(|b| b + v % PAGE) {
                for (c, copy) in &mut self.copies { if (c.0..c.0 + c.2).contains(&at) { copy.src[((at - c.0) / CELL) as usize] = None; } }
            }
            if skip.contains(&Self::base(v)) || (raw && self.fault == ForgetsRawWrites) { continue; }
            if self.fault == ForgetsPageNeighbours {
                let b = Self::base(v);
                let first = self.copies.keys().find(|c| c.0 < b + PAGE && c.0 + c.2 > b);
                if first.is_some_and(|c| v < c.0 || v >= c.0 + c.2) { continue; }
            }
            self.ver.insert(k, self.writes);
            self.va_ver.insert(v, self.writes);
        }
    }
    fn set_map(&mut self, va: u64, pages: &[Option<Page>], queued: bool) {
        for (i, p) in pages.iter().enumerate() {
            let at = va + i as u64 * PAGE;
            let old = match p { Some(p) => self.map.insert(at, *p), None => self.map.remove(&at) };
            if queued && self.fault == ForgetsQueuedMap { continue; }
            if !queued && self.submitted > self.ended && self.fault == ConvertsForPageMovedAway && old != *p {
                if let Some(o) = old { self.moved.entry(o).or_default().insert(at); }
            }
            if !queued && self.submitted > self.ended && self.fault == KeepsPageMovedUnderWork { continue; }
            match p { Some(p) => { self.seen_map.insert(at, *p); } None => { self.seen_map.remove(&at); } }
            if let Some(o) = old { if Some(o) != *p { self.last_page.insert(at, o); } }
            self.returned.remove(&at);
            if p.is_some() {
                self.just_mapped.insert(at);
                if self.copies.iter().any(|(k, c)| k.0 < at + PAGE && k.0 + k.2 > at
                    && c.src.iter().flatten().any(|s| Some(s.0) == *p)) && old != *p { self.returned.insert(at); }
            }
        }
    }
    fn key(&self, k: Key) -> Key { if self.fault == IgnoresFormat { (k.0, 0, k.2, k.3) } else { k } }
    fn keys_of(&self, v: &View) -> Vec<Key> {
        if self.fault == KeepsFirstMips {
            if let Some(&(first, count)) = self.first_mips.get(&(v.va, v.format)) {
                return v.keys().filter(|k| (first..first + count).any(|m| (m as usize) < v.mips.len() && v.key(m) == *k)).collect();
            }
        }
        v.keys().map(|k| self.key(k)).collect()
    }
    /// Every mip a tracked slot names, with the time it was named and its format.
    fn named(&self) -> BTreeMap<Key, (u64, u32)> {
        let mut out: BTreeMap<Key, (u64, u32)> = BTreeMap::new();
        for (v, at) in self.heap.values() {
            for k in self.keys_of(v) { let e = out.entry(k).or_insert((*at, v.format)); e.0 = e.0.max(*at); }
        }
        out
    }
    /// Bring the copies of `keys` up to date. `create`: make the missing ones.
    fn sync(&mut self, keys: &BTreeMap<Key, (u64, u32)>, create: bool) {
        for (&k, &(at, format)) in keys {
            if !self.mapped(&k) || (!create && !self.copies.contains_key(&k)) { continue; }
            if self.fault == NeedsDescriptorCall && !self.asked.contains(&k) { continue; }
            if self.fault == SkipsOverlapped && self.copies.contains_key(&k)
                && keys.iter().any(|(o, t)| t.0 > at && o.0 < k.0 + k.2 && k.0 < o.0 + o.2) { continue; }
            let n = (k.2 / CELL) as usize;
            let src: Vec<Src> = (0..n as u64).map(|i| self.src(k.0 + i * CELL)).collect();
            let mut c = match self.copies.remove(&k) {
                Some(c) => c,
                None => {
                    self.work.allocated += k.2;
                    if self.freed_keys.remove(&k) { self.recent.push_back((self.frame, 0, k.2)); }
                    if self.fault == RefillsWhole {
                        for (o, c) in &mut self.copies { if o.3 == k.3 { c.src.fill(None); } }
                    }
                    let src = if self.fault == TrustsFreed { self.freed_src.remove(&k) } else { None };
                    Copy { format, cells: vec![0; n], src: src.unwrap_or(vec![None; n]), last_ticket: 0, dropped: None }
                }
            };
            for i in 0..n {
                if src[i].is_none() || (c.src[i] == src[i] && self.fault != ConvertsAgain) { continue; }
                let va = k.0 + i as u64 * CELL;
                if self.fault == TrustsReturningPage && self.returned.contains(&Self::base(va))
                    && c.src[i].map(|s| s.0) == src[i].map(|s| s.0) { continue; }
                c.cells[i] = texel(self.value(va), c.format);
                c.src[i] = src[i];
                self.work.converted += CELL;
            }
            self.copies.insert(k, c);
        }
        if self.fault == NeedsDescriptorCall { self.asked.clear(); }
    }
    fn note_desc(&mut self, slot: Slot, v: &View) {
        self.writes += 1;
        self.first_mips.entry((v.va, v.format)).or_insert((v.first, v.count));
        self.grown.entry((v.va, v.format)).or_default().extend(v.keys());
        let keys = self.keys_of(v);
        self.asked.extend(keys);
        self.heap.insert(slot, (v.clone(), self.writes));
    }
}

impl MemSystem for Reference {
    fn map(&mut self, va: u64, pages: &[Option<Page>]) { self.set_map(va, pages, false); }
    fn cpu_write(&mut self, va: u64, bytes: u64, val: u32) { self.write(va, bytes, val, false); }
    fn cpu_read(&mut self, va: u64, bytes: u64) -> Vec<u32> { (0..bytes / CELL).map(|i| self.value(va + i * CELL)).collect() }
    fn write_desc(&mut self, slot: Slot, v: &View) { self.note_desc(slot, v); }
    fn copy_desc(&mut self, dst: Slot, src: Slot) {
        // A slot written by memcpy since the last scan is not known here; `World` does not let scripts copy one.
        if let Some((v, _)) = self.heap.get(&src).cloned() { self.note_desc(dst, &v); }
    }
    fn clear_desc(&mut self, slot: Slot) { self.heap.remove(&slot); }
    fn submit(&mut self, t: Ticket, _: &[Known]) {
        let mut named = self.named();
        if self.fault == ConvertsDropped { for (k, c) in &self.copies { named.entry(*k).or_insert((0, c.format)); } }
        self.sync(&named, true);
        for k in named.keys() { if let Some(c) = self.copies.get_mut(k) { c.last_ticket = t; } }
        self.planned.insert(t, named.keys().copied().collect());
        self.submitted = t;
    }
    fn gpu_end(&mut self, t: Ticket, ops: &[RunOp]) -> Vec<Vec<u32>> {
        let formats = self.named();
        let plan: BTreeMap<Key, (u64, u32)> = self.planned.remove(&t).unwrap_or_default().into_iter()
            .map(|k| (k, formats.get(&k).copied().unwrap_or((0, k.1)))).collect();
        let create = self.fault != FreesInFlight;
        self.sync(&plan, create);
        let mut out = Vec::new();
        for op in ops {
            match op {
                RunOp::Sample { view, mip } => {
                    let k = self.key(view.key(*mip));
                    out.push(self.copies.get(&k).map_or(vec![0; (k.2 / CELL) as usize], |c| c.cells.clone()));
                }
                RunOp::ReadRaw { va, bytes } => out.push(self.cpu_read(*va, *bytes)),
                // Writes go straight to guest memory; the conversions planned after them bring the copies along.
                RunOp::Store { view, mip, val } | RunOp::Target { view, mip, val } => {
                    let k = view.key(*mip);
                    self.write(k.0, k.2, *val, true);
                    self.sync(&plan, create);
                }
                RunOp::WriteRaw { va, bytes, val } => { self.write(*va, *bytes, *val, true); self.sync(&plan, create); }
                RunOp::Map { va, pages } => { self.set_map(*va, pages, true); self.sync(&plan, true); }
            }
        }
        for k in plan.keys() { if let Some(c) = self.copies.get_mut(k) { c.last_ticket = c.last_ticket.max(t); } }
        self.ended = t;
        out
    }
    fn advance(&mut self, heap: &BTreeMap<Slot, View>) -> Work {
        self.frame += 1;
        if self.fault != IgnoresScan {
            for (s, v) in heap {
                if self.heap.get(s).is_none_or(|(o, _)| o != v) { self.note_desc(*s, v); }
            }
            self.heap.retain(|s, _| heap.contains_key(s));
        }
        let mut keep = self.named();
        if self.fault == MipsOnlyGrow {
            let live: BTreeSet<(u64, u32)> = self.heap.values().map(|(v, _)| (v.va, v.format)).collect();
            for (id, keys) in &self.grown { if live.contains(id) { for k in keys { keep.entry(*k).or_insert((0, k.1)); } } }
        }
        let (frame, ended, fault) = (self.frame, self.ended, self.fault);
        while self.recent.front().is_some_and(|r| r.0 + 64 < frame) { self.recent.pop_front(); }
        let (freed, back) = self.recent.iter().fold((0, 0), |a, r| (a.0 + r.1, a.1 + r.2));
        if fault == FreePauses && frame >= self.pause_until && back > 0 && back * 4 > freed { self.pause_until = frame + 900; }
        let mapped: BTreeSet<Key> = self.copies.keys().filter(|k| self.mapped(k)).copied().collect();
        let mut gone = Vec::new();
        for (k, c) in &mut self.copies {
            if keep.contains_key(k) && mapped.contains(k) { c.dropped = None; continue; }
            let since = *c.dropped.get_or_insert(frame);
            let free = match fault {
                NeverFrees => false,
                FreePauses => c.last_ticket <= ended && frame >= self.pause_until,
                FreesInFlight => true,
                ConvertsDropped => frame >= since + 120,
                _ => c.last_ticket <= ended,
            };
            if free { gone.push(*k); }
        }
        for k in gone {
            let c = self.copies.remove(&k).unwrap();
            if fault == TrustsFreed { self.freed_src.insert(k, c.src); }
            if fault == FreesSharedParts {
                let (lo, hi) = (k.0 / PART * PART, (k.0 + k.2).div_ceil(PART) * PART);
                for (o, c) in self.copies.iter_mut().filter(|(o, _)| o.3 == k.3) {
                    for (i, x) in c.cells.iter_mut().enumerate() { if (lo..hi).contains(&(o.0 + i as u64 * CELL)) { *x = 0; } }
                }
            }
            self.work.freed += k.2;
            self.recent.push_back((frame, k.2, 0));
            self.freed_keys.insert(k);
            if fault == BlocksOnFree { self.work.blocked += 1; }
        }
        self.work.held = self.copies.keys().map(|k| k.2).sum();
        std::mem::take(&mut self.work)
    }
}
