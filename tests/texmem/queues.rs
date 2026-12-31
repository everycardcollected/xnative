//! The texmem core with several GPU queues that overtake each other, and page edits that overtake work and are
//! overtaken by it. Random scripts; only the bytes that work reads are judged (main.rs judges memory and work, with one queue).
//! rustc +1.100.0 --edition 2024 -O tests/texmem/queues.rs
//! queues [--from N] [--seeds N] [--fault edit|caught_up] --fault plants one; then every run must find failures
//! The host here follows include/xn_tm.h:
//! * each lane runs its items in order; between lanes any order goes. Page edits are items of lane 0,
//! * conversions of a sync run before anything queued after them, in every lane,
//! * conversions of `catch_up` run at the start of the work, those of `may_store` behind each store, both only where the
//! marks say that the store happened,
//! * the report of a write comes some time after its work has ended,
//! * a conversion is left out when none of its pages is mapped at the moment it runs, and nobody is told. With one page
//! there, all of it runs, and what it reads elsewhere is rubbish.
//! A read must see the page that is mapped at that moment, with every write that ended before the work started and every
//! CPU write from before its submit. A write that runs at the same time may be seen or not.
//! One case no host could get right: a store that lands on a page because a later edit overtook it, for readers that were
//! queued before that edit. Work queued behind the edit must see it. The same when the later edit overtook the reader and
//! brought it the page. Such a read still has to show bytes the page once had, and the result line counts them.
#[path = "../../src/core_rs/texmem/core.rs"] #[allow(dead_code)] mod core;
use crate::core::{Behind, Free, MayStore, Plan, Range, Shape, TexMem, Writer, GRANULE, NO_PAGE, PART};
use std::collections::{BTreeMap, BTreeSet, HashMap, VecDeque};

const CELL: u64 = PART / 4;
const CELLS: usize = (GRANULE / CELL) as usize;
const BASE: u64 = 0x6_0000_0000;
const GRANULES: usize = 6;
const PAGES: u32 = 8;
const LANES: usize = 3;
const SLOTS: u8 = 6;
/// What a conversion reads where no page is.
const RUBBISH: u32 = 0xdead_beef;

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
struct View { va: u64, format: u8, mips: Vec<(u64, u64)>, first: u32, count: u32 }
type Kind = (u8, Vec<(u64, u64)>);

#[derive(Clone, Debug)]
enum Op { Sample { slot: u8, mip: u32 }, Store { slot: u8, mip: u32, val: u32 } }
#[derive(Clone, Debug)]
enum Ev {
    Desc { slot: u8, view: View },
    Clear { slot: u8 },
    Cpu { page: u32, cell: usize, n: usize, val: u32 },
    Edit { g: usize, pages: Vec<u32> },
    Submit { lane: usize, ops: Vec<Op> },
    /// The lane makes one step: a page edit, the start of a work item, or one op of it.
    Run { lane: usize },
    /// The oldest report but `n`.
    Report { n: usize },
    /// The conversions of the oldest sync run before anybody needs them.
    Early,
    Scan,
}

#[derive(Clone)]
struct Job { ops: Vec<(Op, View, u32)>, start: Vec<Behind>, behind: Vec<Behind>, token: u64, submitted: u64, started: Option<u64>, next: usize }
enum What { Edit { g: usize, pages: Vec<u32> }, Work(Job) }
struct Item { at: u64, what: What }
#[derive(Copy, Clone, PartialEq)]
enum By { Cpu, Work(u64, u64) }   // work, and the edit that brought the page

#[derive(Default)]
struct World {
    core: TexMem<Kind>,
    map: [Option<u32>; GRANULES],
    edit: [u64; GRANULES],                    // the edit that made it so
    mem: Vec<[u32; CELLS]>,
    /// What each cell held before: the value, when it was overwritten, and by whom.
    old: HashMap<(u32, usize), Vec<(u32, u64, By)>>,
    ended: HashMap<u64, u64>,                 // work -> when
    armed: HashMap<u32, u8>,
    slots: BTreeMap<u8, View>,
    storage: HashMap<u32, HashMap<u64, u32>>,
    lanes: [VecDeque<Item>; LANES],
    syncs: VecDeque<(u64, Vec<Range>)>,       // conversions of a sync, and the last position queued before it
    reports: VecDeque<(u64, u64)>,            // (work, token)
    marks: BTreeSet<(u64, u32)>,
    at: u64,
    time: u64,
    fault_edit: bool,
    fault_caught_up: bool,
    reads: u64,
    excused: u64,
    error: Option<String>,
}

fn tag(id: u32, mip: u32) -> u32 { id << 4 | mip }
fn mask(v: &View) -> u16 { (v.first..v.first + v.count).fold(0, |m, k| m | 1 << k) }

impl World {
    fn new(faults: (bool, bool)) -> World {
        let mut w = World { mem: vec![[0; CELLS]; PAGES as usize], fault_edit: faults.0, fault_caught_up: faults.1, ..Default::default() };
        for g in 0..GRANULES { w.map[g] = Some(g as u32); }
        for p in 0..PAGES as usize { for c in 0..CELLS { w.mem[p][c] = (p * CELLS + c) as u32 + 1_000_000; } }
        w
    }
    /// Everything up to this position has been executed.
    fn executed(&self) -> u64 {
        self.lanes.iter().filter_map(|l| l.front()).map(|i| i.at - 1).chain(self.syncs.front().map(|s| s.0)).min().unwrap_or(self.at)
    }
    fn place(&self, va: u64) -> Option<(u32, usize)> {
        let g = ((va - BASE) / GRANULE) as usize;
        self.map[g].map(|p| (p, (va % GRANULE / CELL) as usize))
    }
    fn write(&mut self, page: u32, cell: usize, val: u32, by: By) {
        let was = std::mem::replace(&mut self.mem[page as usize][cell], val);
        self.old.entry((page, cell)).or_default().push((was, self.time, by));
    }
    fn id(&self, v: &View) -> Option<u32> { self.core.find(v.va, &(v.format, v.mips.clone())).map(|x| x.0) }
    fn apply(&mut self, p: Plan) -> Vec<Range> {
        for a in &p.arm { self.armed.insert(a.page, self.core.armed(a.page)); }
        for r in &p.ranges { self.storage.entry(r.id).or_default(); }
        self.core.handed(&p.ranges);
        p.ranges
    }
    /// `only`: where the copy has bytes already.
    fn convert(&mut self, r: &Range, only: bool) {
        let cells = r.lo / CELL..r.hi.div_ceil(CELL);
        if cells.clone().all(|c| self.place(r.va + c * CELL).is_none()) { return; }
        for c in cells {
            let val = self.place(r.va + c * CELL).map_or(RUBBISH, |(p, i)| self.mem[p as usize][i]);
            let Some(s) = self.storage.get_mut(&r.id) else { continue };
            if !only || s.contains_key(&c) { s.insert(c, val); }
        }
    }
    fn syncs_before(&mut self, at: u64) {
        while self.syncs.front().is_some_and(|s| s.0 < at) { for r in self.syncs.pop_front().unwrap().1 { self.convert(&r, false); } }
    }
    fn gated(&mut self, list: &[Behind], tag: Option<u32>) {
        for b in list { if tag.is_none_or(|t| t == b.tag) && self.marks.contains(&(b.token, b.tag)) { self.convert(&b.range, true); } }
    }

    fn step(&mut self, e: &Ev) {
        self.time += 1;
        match e {
            Ev::Desc { slot, view } => {
                self.slots.insert(*slot, view.clone());
                let id = match self.id(view) {
                    Some(id) => id,
                    None => {
                        let bytes = view.mips.iter().map(|m| m.0 + m.1).max().unwrap();
                        let shape = Shape::new(view.va, bytes, view.mips.iter().enumerate().map(|(i, m)| (m.0, m.1, i as u32)));
                        let map = self.map;
                        self.core.add(shape, (view.format, view.mips.clone()), 0, |va| map[((va - BASE) / GRANULE) as usize].unwrap_or(NO_PAGE))
                    }
                };
                self.core.name(id, mask(view));
            }
            Ev::Clear { slot } => { self.slots.remove(slot); }
            Ev::Cpu { page, cell, n, val } => for c in *cell..(cell + n).min(CELLS) {
                let part = 1u8 << (c as u64 * CELL / PART);
                if self.armed.get(page).is_some_and(|a| a & part != 0) {
                    self.core.wrote(*page, part, Writer::Cpu, 0);
                    self.armed.insert(*page, self.core.armed(*page));
                }
                self.write(*page, c, val + c as u32, By::Cpu);
            },
            Ev::Edit { g, pages } => {
                let va = BASE + *g as u64 * GRANULE;
                if self.fault_edit { self.core.edit_queued_in_order(va, pages); } else { self.core.edit_queued(va, pages); }
                self.at += 1;
                self.lanes[0].push_back(Item { at: self.at, what: What::Edit { g: *g, pages: pages.clone() } });
            }
            Ev::Submit { lane, ops } => self.submit(*lane, ops),
            Ev::Run { lane } => self.run(*lane),
            Ev::Report { n } => if !self.reports.is_empty() {
                let (_, token) = self.reports.remove(n % self.reports.len()).unwrap();
                let tags: Vec<(u32, Writer)> = self.marks.iter().filter(|m| m.0 == token).map(|m| (m.1, Writer::Raw)).collect();
                self.core.stored(token, &tags, true);
            },
            Ev::Early => if let Some(s) = self.syncs.front() { let at = s.0 + 1; self.syncs_before(at); }
            Ev::Scan => self.scan(),
        }
        self.core.verify();
    }
    fn submit(&mut self, lane: usize, ops: &[Op]) {
        let mut list = Vec::new();
        for o in ops {
            let (Op::Sample { slot, mip } | Op::Store { slot, mip, .. }) = o;
            let Some(v) = self.slots.get(slot) else { continue };
            list.push((o.clone(), v.clone(), v.first + mip % v.count));
        }
        if list.is_empty() { return; }
        let mut p = Plan::default();
        self.core.plan(u64::MAX, &mut p);
        let ranges = self.apply(p);
        self.syncs.push_back((self.at, ranges));
        let mut start = Vec::new();
        self.core.catch_up(&mut start);
        if self.fault_caught_up { self.core.caught_up(&start); }
        let (mut token, mut behind) = (0, Vec::new());
        if list.iter().any(|o| matches!(o.0, Op::Store { .. })) {
            let mut what: BTreeMap<u32, MayStore> = BTreeMap::new();
            for v in self.slots.values() {
                let id = self.id(v).unwrap();
                for m in v.first..v.first + v.count {
                    let (off, bytes) = v.mips[m as usize];
                    what.insert(tag(id, m), MayStore { va: v.va + off, bytes, tag: tag(id, m) });
                }
            }
            let (map, what) = (self.map, what.into_values().collect::<Vec<_>>());
            token = self.core.may_store(&what, usize::MAX, |va| map[((va - BASE) / GRANULE) as usize].unwrap_or(NO_PAGE), &mut behind).unwrap();
        }
        self.at += 1;
        let job = Job { ops: list, start, behind, token, submitted: self.time, started: None, next: 0 };
        self.lanes[lane].push_back(Item { at: self.at, what: What::Work(job) });
    }
    fn run(&mut self, lane: usize) {
        let Some(Item { at, what }) = self.lanes[lane].pop_front() else { return };
        self.syncs_before(at);
        let mut job = match what {
            What::Edit { g, pages } => {
                // Still at the head while it runs.
                let executed = self.lanes.iter().filter_map(|l| l.front()).map(|i| i.at - 1).chain([at - 1]).chain(self.syncs.front().map(|s| s.0)).min().unwrap();
                for (i, p) in pages.iter().enumerate() {
                    self.map[g + i] = (*p != NO_PAGE).then_some(*p);
                    self.edit[g + i] = at;
                }
                let hit = self.core.map(BASE + g as u64 * GRANULE, &pages, executed);
                let mut p = Plan { edit: Some(executed), ..Plan::default() };
                for id in hit { self.core.plan_one(id, true, &mut p); }
                for r in self.apply(p) { self.convert(&r, false); }
                let mut drops = Vec::new();
                self.core.take_drops(&mut drops);
                self.core.handed(&drops);
                for d in drops { if let Some(s) = self.storage.get_mut(&d.id) { s.retain(|c, _| c * CELL < d.lo || c * CELL >= d.hi); } }
                return;
            }
            What::Work(j) => j,
        };
        if job.started.is_none() {
            job.started = Some(self.time);
            let start = std::mem::take(&mut job.start);
            self.gated(&start, None);
        } else if job.next < job.ops.len() {
            let (op, v, mip) = job.ops[job.next].clone();
            job.next += 1;
            let id = self.id(&v).unwrap();
            let (off, bytes) = v.mips[mip as usize];
            for c in off / CELL..(off + bytes) / CELL {
                let Some((page, i)) = self.place(v.va + c * CELL) else { continue };
                match op {
                    Op::Store { val, .. } => self.write(page, i, val + c as u32, By::Work(at, self.edit[((v.va + c * CELL - BASE) / GRANULE) as usize])),
                    Op::Sample { .. } => self.judge(at, &job, id, &v, c, page, i),
                }
            }
            if matches!(op, Op::Store { .. }) {
                self.marks.insert((job.token, tag(id, mip)));
                self.gated(&job.behind, Some(tag(id, mip)));
            }
        }
        if job.next < job.ops.len() { return self.lanes[lane].push_front(Item { at, what: What::Work(job) }); }
        self.ended.insert(at, self.time);
        if job.token != 0 { self.reports.push_back((at, job.token)); }
    }
    fn judge(&mut self, at: u64, job: &Job, id: u32, v: &View, c: u64, page: u32, i: usize) {
        self.reads += 1;
        let got = self.storage.get(&id).and_then(|s| s.get(&c)).copied();
        let want = self.mem[page as usize][i];
        if got == Some(want) { return; }
        let (here, mut late) = (self.edit[((v.va + c * CELL - BASE) / GRANULE) as usize], false);
        for (val, when, by) in self.old.get(&(page, i)).into_iter().flatten().rev() {
            let at_once = match by {
                By::Cpu => *when > job.submitted,
                By::Work(w, _) => *w != at && self.ended.get(w).is_none_or(|e| *e > job.started.unwrap()),
            };
            // The edits that brought the page to the writer or to the reader came after the reader.
            let edited = here > at || matches!(by, By::Work(w, edit) if edit > w && *edit > at);
            if !at_once && !edited { break; }
            late |= !at_once;
            if got == Some(*val) { self.excused += late as u64; return; }
        }
        self.error.get_or_insert(format!("work {at} reads texture {id} at {:x} (page {page}): {got:?}, expected {want}", v.va + c * CELL));
    }
    fn scan(&mut self) {
        self.core.scan_begin();
        for v in self.slots.values() { let id = self.core.find(v.va, &(v.format, v.mips.clone())).unwrap().0; self.core.scan_saw(id, mask(v)); }
        self.core.scan_end(true, self.at);
        let mut free: Vec<Free> = Vec::new();
        self.core.take_free(usize::MAX, self.executed(), &mut free);
        for f in free {
            let gated = self.lanes.iter().flatten().any(|i| matches!(&i.what, What::Work(j) if j.start.iter().chain(&j.behind).any(|b| b.range.id == f.id)));
            if gated || self.syncs.iter().any(|s| s.1.iter().any(|r| r.id == f.id)) { self.core.not_freed(f.id); continue; }
            self.storage.remove(&f.id);
            assert!(self.core.freed(f.id));
        }
    }
}

struct Rng(u64);
impl Rng {
    fn n(&mut self, n: u64) -> u64 {
        self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.0;
        z = (z ^ z >> 30).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ z >> 27).wrapping_mul(0x94D0_49BB_1331_11EB);
        (z ^ z >> 31) % n
    }
}

fn script(seed: u64) -> Vec<Ev> {
    let mut r = Rng(seed.wrapping_mul(0x1_0000_0001));
    let mips = [vec![(0, GRANULE), (GRANULE, PART)], vec![(0, PART / 2), (PART / 2, PART / 2)], vec![(0, 2 * GRANULE)], vec![(0, PART), (PART, PART / 2), (PART * 3 / 2, PART / 4)]];
    let mut out = Vec::new();
    for i in 0..100u32 {
        let val = 1000 * (i + 1);
        out.push(match r.n(100) {
            0..16 => {
                let mips = mips[r.n(4) as usize].clone();
                let va = BASE + r.n(GRANULES as u64 - 2) * GRANULE + if mips[0].1 < GRANULE { r.n(3) * PART } else { 0 };
                let first = r.n(mips.len() as u64) as u32;
                let count = 1 + r.n(mips.len() as u64 - first as u64) as u32;
                Ev::Desc { slot: r.n(SLOTS as u64) as u8, view: View { va, format: r.n(2) as u8, mips, first, count } }
            }
            16..19 => Ev::Clear { slot: r.n(SLOTS as u64) as u8 },
            19..25 => Ev::Cpu { page: r.n(PAGES as u64) as u32, cell: r.n(CELLS as u64) as usize, n: 1 + r.n(6) as usize, val },
            25..32 => {
                let g = r.n(GRANULES as u64 - 1) as usize;
                Ev::Edit { g, pages: (0..1 + r.n(2)).map(|_| if r.n(8) == 0 { NO_PAGE } else { r.n(PAGES as u64) as u32 }).collect() }
            }
            32..48 => Ev::Submit { lane: r.n(LANES as u64) as usize, ops: (0..1 + r.n(4)).map(|k| {
                let (slot, mip) = (r.n(SLOTS as u64) as u8, r.n(4) as u32);
                if r.n(3) == 0 { Op::Store { slot, mip, val: val + 100 * k as u32 } } else { Op::Sample { slot, mip } }
            }).collect() },
            48..86 => Ev::Run { lane: r.n(LANES as u64) as usize },
            86..92 => Ev::Report { n: r.n(4) as usize },
            92..94 => Ev::Early,
            _ => Ev::Scan,
        });
    }
    out
}
fn play(evs: &[Ev], faults: (bool, bool)) -> (Option<String>, u64, u64) {
    let mut w = World::new(faults);
    let run = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        for e in evs { w.step(e); if w.error.is_some() { return; } }
        while w.lanes.iter().any(|l| !l.is_empty()) { for lane in 0..LANES { w.step(&Ev::Run { lane }); } if w.error.is_some() { return; } }
    }));
    if run.is_err() { w.error = Some("panicked".into()); }
    (w.error, w.reads, w.excused)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let num = |name: &str, or: u64| args.iter().position(|a| a == name).map_or(or, |i| args[i + 1].parse().expect("a number"));
    let fault = args.iter().position(|a| a == "--fault").map(|i| args[i + 1].as_str());
    let faults = match fault { None => (false, false), Some("edit") => (true, false), Some("caught_up") => (false, true), Some(x) => panic!("no fault {x}") };
    std::panic::set_hook(Box::new(|_| {}));
    let (from, seeds) = (num("--from", 0), num("--seeds", 2000));
    let (mut failed, mut reads, mut shown) = (Vec::new(), 0, 0);
    let mut excused = 0;
    for seed in from..from + seeds {
        let mut evs = script(seed);
        let (error, n, x) = play(&evs, faults);
        reads += n;
        excused += x;
        if error.is_none() { continue; }
        failed.push(seed);
        if shown == 3 { continue; }
        shown += 1;
        let mut again = true;
        while std::mem::take(&mut again) {
            let mut i = evs.len();
            while i > 0 {
                i -= 1;
                let e = evs.remove(i);
                if play(&evs, faults).0.is_some() { again = true; } else { evs.insert(i, e); }
            }
        }
        println!("seed {seed}: {} events", evs.len());
        for e in &evs { println!("    {e:?}"); }
        println!("  -> {}", play(&evs, faults).0.unwrap());
    }
    let good = failed.is_empty() == fault.is_none();
    println!("{} {seeds} seeds queues{}: {} failed{}, {reads} reads judged, {excused} behind a later edit", if good { "ok  " } else { "FAIL" }, fault.map_or(String::new(), |f| format!(", planted {f}")), failed.len(), failed.first().map_or(String::new(), |s| format!(", first {s}")));
    std::process::exit(!good as i32);
}
