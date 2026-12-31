//! The texmem core behind the `MemSystem` contract. It plays the host the way the game's host works:
//! * a CPU store faults only on an armed part; an unarmed store tells the core nothing,
//! * a conversion is planned at submit, runs when the GPU gets to it, and reads the memory mapped at that moment,
//! * every page edit has a place in the queue: one made on the CPU takes effect for the GPU when the work submitted before it
//! has ended. The CPU sees it at once,
//! * storage goes back when the core says so,
//! * a GPU write marks what it wrote. The conversions that `submit` put behind the stores of the ticket, or at the start
//! of a later one, run where the marks say so. The core hears of the write when its ticket has ended, not before,
//! * the descriptor scan runs once per frame, a plain copy of descriptor words calls nothing.
use crate::contract::*;
use crate::core::{self as tm, Arm, Behind, Free, MayStore, Plan, Range, Shape, TexMem, Writer, NO_PAGE};
use std::collections::{BTreeMap, HashMap};

type Kind = (u32, Vec<(u64, u64)>);

struct Tex { va: u64, bytes: u64 }
/// Storage: the converted cells (absent = never converted, reads as the poison value).
#[derive(Clone, Default)]
struct Storage { cells: HashMap<u64, u32> }
const POISON: u32 = 0xdead_beef;

#[derive(Default)]
pub struct Adapter {
    core: TexMem<Kind>,
    map: BTreeMap<u64, Page>,             // as the GPU sees it
    cpu_map: BTreeMap<u64, Page>,
    /// Edits made on the CPU, applied when this ticket has ended.
    late: Vec<(Ticket, u64, Vec<Option<Page>>)>,
    mem: HashMap<(Page, u64), u32>,
    armed: HashMap<Page, u8>,             // the page table's view of write protection
    tex: HashMap<u32, Tex>,
    storage: HashMap<u32, Storage>,
    slots: BTreeMap<Slot, View>,          // the words of each slot at its last call or scan
    /// Conversions planned at the submit of a ticket: they run when it starts.
    pending: BTreeMap<Ticket, Vec<Range>>,
    /// Tickets whose writes are not reported yet. For each stretch of ops between page edits: its first op, the token, and the
    /// conversions behind its writes.
    writes: BTreeMap<Ticket, Vec<(usize, u64, Vec<Behind>)>>,
    /// Conversions at the start of a ticket, behind stores of earlier ones.
    starts: BTreeMap<Ticket, Vec<Behind>>,
    marks: std::collections::BTreeSet<(u64, u32)>,   // (token, tag): written
    submitted: Ticket,
    ended: Ticket,
    converted0: u64,
    work: Work,
    pub check: bool,
}

impl Adapter {
    pub fn new() -> Self { Adapter { check: true, ..Default::default() } }
    pub fn stats(&self) -> tm::Stats { self.core.stats() }

    fn page_at(&self, va: u64) -> Option<Page> { self.map.get(&(va / PAGE * PAGE)).copied() }
    fn load(&self, va: u64) -> u32 {
        self.page_at(va).and_then(|p| self.mem.get(&(p, va % PAGE / CELL)).copied()).unwrap_or(0)
    }
    fn cpu_page(&self, va: u64) -> Option<Page> { self.cpu_map.get(&(va / PAGE * PAGE)).copied() }
    fn store(&mut self, va: u64, bytes: u64, val: u32, cpu: bool) {
        for i in 0..bytes / CELL {
            let v = va + i * CELL;
            if let Some(p) = if cpu { self.cpu_page(v) } else { self.page_at(v) } { self.mem.insert((p, v % PAGE / CELL), val); }
        }
    }
    /// (page, parts) the CPU sees under [va, va + bytes).
    fn parts(&self, va: u64, bytes: u64) -> Vec<(Page, u8)> {
        let mut out: Vec<(Page, u8)> = Vec::new();
        let mut a = va / tm::PART * tm::PART;
        while a < va + bytes {
            if let Some(p) = self.cpu_page(a) {
                let bit = 1u8 << (a % PAGE / tm::PART);
                match out.last_mut() { Some(x) if x.0 == p => x.1 |= bit, _ => out.push((p, bit)) }
            }
            a += tm::PART;
        }
        out
    }
    fn id_of(&mut self, v: &View) -> u32 {
        let kind = (v.format, v.mips.clone());
        if let Some((id, _)) = self.core.find(v.va, &kind) { return id; }
        let bytes = v.mips.iter().map(|m| m.0 + m.1).max().unwrap();
        let shape = Shape::new(v.va, bytes, v.mips.iter().enumerate().map(|(i, m)| (m.0, m.1, i as u32)));
        let map = &self.map;
        let id = self.core.add(shape, kind, 0, |va| map.get(&va).copied().unwrap_or(NO_PAGE));
        self.tex.insert(id, Tex { va: v.va, bytes });
        id
    }
    fn mask(v: &View) -> u16 { (v.first..v.first + v.count).fold(0, |a, m| a | 1 << m.min(15)) }

    /// Protect, make the storage, and return the conversions for the caller to queue.
    fn apply(&mut self, p: Plan) -> Vec<Range> {
        for &Arm { page, .. } in &p.arm { self.armed.insert(page, self.core.armed(page)); }
        assert!(p.exports.is_empty(), "no surfaces here");
        for r in &p.ranges {
            if !self.storage.contains_key(&r.id) {
                self.storage.insert(r.id, Storage::default());
                self.work.allocated += self.tex[&r.id].bytes;
            }
        }
        self.core.handed(&p.ranges);
        if self.check { self.core.verify(); }
        p.ranges
    }
    /// The GPU reaches these conversions.
    fn convert(&mut self, list: Vec<Range>) {
        for r in list {
            let va = self.tex[&r.id].va;
            let vals: Vec<(u64, Option<u32>)> = (r.lo / CELL..r.hi.div_ceil(CELL))
                .map(|c| (c, self.page_at(va + c * CELL).map(|_| self.load(va + c * CELL)))).collect();
            let Some(s) = self.storage.get_mut(&r.id) else { continue };
            for (c, v) in vals { if let Some(v) = v { s.cells.insert(c, v); } }
        }
    }
    /// These edits take effect at this place in the queue, with no work between them. What work behind them can use is
    /// converted now; with none behind them (`last`), the next submit does it.
    fn set_map(&mut self, list: &[(u64, Vec<Option<Page>>)], last: bool) {
        let mut hit = Vec::new();
        for (va, pages) in list {
            Self::edit(&mut self.map, *va, pages);
            hit.extend(self.core.map(*va, &Self::to(pages), self.ended));
        }
        let mut p = Plan { edit: Some(self.ended), ..Plan::default() };
        if last { hit.clear(); }
        for id in hit { self.core.plan_one(id, true, &mut p); }
        let list = self.apply(p);
        self.convert(list);
        // The work before the edit has ended and the work behind it finds no page: the parts go at once.
        let mut drops = Vec::new();
        self.core.take_drops(&mut drops);
        self.drop_parts(drops);
    }
    fn edit(map: &mut BTreeMap<u64, Page>, va: u64, pages: &[Option<Page>]) {
        for (i, p) in pages.iter().enumerate() {
            let at = va + i as u64 * PAGE;
            match p { Some(p) => { map.insert(at, *p); } None => { map.remove(&at); } }
        }
    }
    fn to(pages: &[Option<Page>]) -> Vec<u32> { pages.iter().map(|p| p.unwrap_or(NO_PAGE)).collect() }
    fn drop_parts(&mut self, parts: Vec<Range>) {
        self.core.handed(&parts);
        for d in parts { if let Some(s) = self.storage.get_mut(&d.id) { s.cells.retain(|&c, _| c * CELL < d.lo || c * CELL >= d.hi); } }
    }
    /// A write by address: the op's place in the ticket.
    fn op_tag(at: usize) -> u32 { 1 << 31 | at as u32 }
    /// A descriptor of one mip, as the row of a shader-writable view.
    fn tag(id: u32, mip: u32) -> u32 { id << 4 | mip }
    /// Everything a shader of the next ticket could store to: the host knows the descriptors, not which of them are used.
    fn may_store(&self) -> Vec<MayStore> {
        let mut out: BTreeMap<u32, MayStore> = BTreeMap::new();
        for v in self.slots.values() {
            let Some((id, _)) = self.core.find(v.va, &(v.format, v.mips.clone())) else { continue };
            for m in v.first..v.first + v.count {
                let ((va, bytes), tag) = (v.range(m), Self::tag(id, m));
                out.insert(tag, MayStore { va, bytes, tag });
            }
        }
        out.into_values().collect()
    }
    /// The GPU reaches conversions that depend on marks. One whose tile is not there does nothing.
    fn gated(&mut self, list: &[Behind], on: impl Fn(&Behind) -> bool) {
        for b in list.iter().filter(|b| on(b)) {
            let r = b.range;
            for c in r.lo / CELL..r.hi.div_ceil(CELL) {
                if self.page_at(r.va + c * CELL).is_none() { continue; }
                let x = self.load(r.va + c * CELL);
                if let Some(old) = self.storage.get_mut(&r.id).and_then(|s| s.cells.get_mut(&c)) { *old = x; self.work.converted += CELL; }
            }
        }
    }
    /// Op `at` of ticket `t` writes: the marks, then the conversions behind it.
    fn gpu_write(&mut self, t: Ticket, at: usize, tag: u32, va: u64, bytes: u64, val: u32) {
        self.store(va, bytes, val, false);
        let (_, token, behind) = self.writes[&t].iter().rfind(|s| s.0 <= at).expect("the first stretch starts at 0").clone();
        self.marks.insert((token, tag));
        self.gated(&behind, |b| b.tag == tag);
    }
    fn sample(&self, v: &View, mip: u32) -> Vec<u32> {
        let (va, bytes) = v.range(mip);
        let Some((id, _)) = self.core.find(v.va, &(v.format, v.mips.clone())) else {
            return vec![POISON; (bytes / CELL) as usize];
        };
        let now = self.storage.get(&id);
        (0..bytes / CELL).map(|i| {
            let c = (va + i * CELL - v.va) / CELL;
            now.and_then(|s| s.cells.get(&c)).map_or(POISON, |&x| texel(x, v.format))
        }).collect()
    }
}

impl MemSystem for Adapter {
    fn map(&mut self, va: u64, pages: &[Option<Page>]) {
        Self::edit(&mut self.cpu_map, va, pages);
        if self.ended == self.submitted { return self.set_map(&[(va, pages.to_vec())], true); }
        self.core.edit_queued_in_order(va, &Self::to(pages));
        self.late.push((self.submitted, va, pages.to_vec()));
    }
    fn cpu_write(&mut self, va: u64, bytes: u64, val: u32) {
        for (p, parts) in self.parts(va, bytes) {
            let armed = self.armed.get(&p).copied().unwrap_or(0);
            if armed & parts != 0 {
                self.core.wrote(p, armed & parts, Writer::Cpu, 0);
                self.armed.insert(p, self.core.armed(p));
            }
        }
        self.store(va, bytes, val, true);
    }
    fn cpu_read(&mut self, va: u64, bytes: u64) -> Vec<u32> {
        (0..bytes / CELL).map(|i| self.cpu_page(va + i * CELL).and_then(|p| self.mem.get(&(p, (va + i * CELL) % PAGE / CELL)).copied()).unwrap_or(0)).collect()
    }

    fn write_desc(&mut self, slot: Slot, v: &View) {
        self.slots.insert(slot, v.clone());
        let id = self.id_of(v);
        self.core.name(id, Self::mask(v));
    }
    /// A source slot this host never saw written was filled by a plain copy: the scan finds that one.
    fn copy_desc(&mut self, dst: Slot, src: Slot) { if let Some(v) = self.slots.get(&src).cloned() { self.write_desc(dst, &v); } }
    fn clear_desc(&mut self, slot: Slot) { self.slots.remove(&slot); }

    fn submit(&mut self, t: Ticket, known: &[Known]) {
        let mut p = Plan::default();
        self.core.plan(u64::MAX, &mut p);
        let list = self.apply(p);
        self.pending.insert(t, list);
        let mut start = Vec::new();
        self.core.catch_up(&mut start);
        self.core.caught_up(&start);   // there is one queue here
        self.starts.insert(t, start);
        // One stretch after the other, each behind the page edit before it. Any ticket may store through any descriptor:
        // nothing tells this host that a ticket does not.
        let edits: Vec<&Known> = known.iter().filter(|k| matches!(k.what, KnownOp::Map { .. })).collect();
        let mut stretches = Vec::new();
        for i in 0..=edits.len() {
            let from = if i == 0 { 0 } else { edits[i - 1].at };
            if i > 0 && let KnownOp::Map { va, pages } = &edits[i - 1].what {
                self.core.edit_queued_in_order(*va, &Self::to(pages));   // there is one queue here
            }
            let mut what = self.may_store();
            for k in known.iter().filter(|k| k.at >= from && edits.get(i).is_none_or(|e| k.at < e.at)) {
                let (va, bytes) = match &k.what { KnownOp::Target { view, mip } => view.range(*mip), KnownOp::WriteRaw { va, bytes } => (*va, *bytes), KnownOp::Map { .. } => continue };
                what.push(MayStore { va, bytes, tag: Self::op_tag(k.at) });
            }
            let (map, mut behind) = (&self.map, Vec::new());
            let token = self.core.may_store(&what, usize::MAX, |va| map.get(&va).copied().unwrap_or(NO_PAGE), &mut behind).unwrap();
            stretches.push((from, token, behind));
        }
        self.writes.insert(t, stretches);
        self.submitted = t;
    }
    fn gpu_start(&mut self, t: Ticket) {
        let list = self.pending.remove(&t).unwrap_or_default();
        self.convert(list);
        let list = self.starts.remove(&t).unwrap_or_default();
        let marks = self.marks.clone();
        self.gated(&list, |b| marks.contains(&(b.token, b.tag)));
    }
    fn gpu_end(&mut self, t: Ticket, ops: &[RunOp]) -> Vec<Vec<u32>> {
        let mut out = Vec::new();
        for (at, op) in ops.iter().enumerate() {
            match op {
                RunOp::Sample { view, mip } => out.push(self.sample(view, *mip)),
                RunOp::Store { view, mip, val } => {
                    let (va, b) = view.range(*mip);
                    let id = self.core.find(view.va, &(view.format, view.mips.clone())).expect("it was named").0;
                    self.gpu_write(t, at, Self::tag(id, *mip), va, b, *val);
                }
                RunOp::Target { view, mip, val } => { let (va, b) = view.range(*mip); self.gpu_write(t, at, Self::op_tag(at), va, b, *val); }
                RunOp::ReadRaw { va, bytes } => out.push((0..*bytes / CELL).map(|i| self.load(*va + i * CELL)).collect()),
                RunOp::WriteRaw { va, bytes, val } => self.gpu_write(t, at, Self::op_tag(at), *va, *bytes, *val),
                RunOp::Map { va, pages } => {
                    Self::edit(&mut self.cpu_map, *va, pages);
                    self.set_map(&[(*va, pages.clone())], false);
                }
            }
        }
        for (_, token, _) in self.writes.remove(&t).expect("submitted") {
            let tags: Vec<(u32, Writer)> = self.marks.iter().filter(|m| m.0 == token).map(|m| (m.1, Writer::Raw)).collect();
            self.core.stored(token, &tags, true);
        }
        if self.check { self.core.verify(); }
        let used: std::collections::BTreeSet<u64> = self.starts.values().flatten().map(|b| b.token).collect();
        self.marks.retain(|m| used.contains(&m.0));
        self.ended = t;
        let late: Vec<_> = self.late.extract_if(.., |l| l.0 == t).map(|l| (l.1, l.2)).collect();
        self.set_map(&late, self.submitted == t);
        out
    }

    fn advance(&mut self, heap: &BTreeMap<Slot, View>) -> Work {
        self.core.scan_begin();
        self.slots = heap.clone();   // a later copy reads the words that are there, whoever wrote them
        for v in heap.values() {
            if let Some((id, _)) = self.core.find(v.va, &(v.format, v.mips.clone())) { self.core.scan_saw(id, Self::mask(v)); }
        }
        self.core.scan_end(true, self.submitted);
        let mut free: Vec<Free> = Vec::new();
        self.core.take_free(usize::MAX, self.ended, &mut free);
        for f in free {
            // The core waited for all work that could use it (here, executed is ended), so it goes at once. If later work reads
            // it after all, it finds nothing, and the script fails. The game's host may keep it a little longer.
            self.storage.remove(&f.id).expect("the core frees what exists");
            self.work.freed += self.tex[&f.id].bytes;
            assert!(self.core.freed(f.id));
        }
        let mut parts = Vec::new();
        self.core.take_mips(usize::MAX, self.ended, &mut parts);
        self.drop_parts(parts);
        if self.check { self.core.verify(); }
        self.work.held = self.storage.values().map(|s| s.cells.len() as u64 * CELL).sum();
        let total = self.core.stats().converted;
        self.work.converted += total - std::mem::replace(&mut self.converted0, total);
        std::mem::take(&mut self.work)
    }
}
