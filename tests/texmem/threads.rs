//! The owner under real threads. Guest writers, the submitting thread, an early-convert thread (disk reads),
//! the descriptor scan and the release run at once; one GPU thread runs what was queued, in order.
//!
//! Every write gets a number that only grows on its part, tagged with the physical page. Before a submit the test notes the
//! number of every part. When the GPU samples a texture for that submit, each part it reads must come from the page mapped
//! at that point of the GPU order, with a number at least as high as the noted one. Nothing else is assumed.
//! The GPU writes too, by address, in the order of its queue: a draw behind such a write must see its number.
//! Textures also go and come back with each other's handles, lose the descriptors of single mips, and are used by commands
//! without a descriptor. Each planted fault must be caught as what it is, not by any failure.
#![allow(dead_code)]
#[path = "../../src/core_rs/texmem/core.rs"] pub mod core;
#[path = "../../src/core_rs/texmem/lock.rs"] #[allow(dead_code)] mod lock;
#[path = "../../src/core_rs/texmem/shared.rs"] pub mod shared;
use self::core::{Arm, Export, Free, Range, Shape, Writer, GRANULE, NO_PAGE, PART};
use shared::{Host, Shared};
use std::collections::{HashMap, VecDeque};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering::SeqCst};
use std::sync::{Arc, Condvar, Mutex, OnceLock, RwLock};
use std::time::{Duration, Instant};

const PAGES: usize = 24;
const TEXES: usize = 20;
const VA: u64 = 0x6_0000_0000;
/// A sampled part of a mapped page holds page << 40 | number.
const EMPTY: u64 = u64::MAX;

struct Prot { armed: u8, rev: u32 }
struct Page { prot: Mutex<Prot>, data: [AtomicU64; 4] }

enum Job {
    Convert(Vec<Range>),
    /// ((texture, mips), the numbers noted before the submit), checked against the mapping of this point.
    Draw(Vec<(usize, u32, u16)>, Arc<Vec<[u64; 4]>>),
    Map(u64, Vec<u32>),
    Free(u32),
    /// The storage of these parts goes back.
    Drop(Vec<Range>),
    /// The GPU writes one part.
    Write(u64),
    Stop,
}
#[derive(Default)]
struct Queue { q: Mutex<VecDeque<Job>>, cv: Condvar }

/// What a handle's descriptor row shows. Released storage stays visible to work queued before the release, until the next
/// conversion replaces it or the queue reaches the release.
#[derive(Default)]
struct Copied { parts: HashMap<u64, u64>, released: bool, queued: u32, owner: u32 }

struct Sim {
    pages: Vec<Page>,
    /// The GPU's page table: only the GPU thread changes it.
    table: RwLock<HashMap<u64, u32>>,
    queue: Queue,
    copies: Mutex<HashMap<u32, Copied>>,
    /// Planted faults, for the test of the test.
    fault: u32,
    rng: AtomicU32,
    /// Jobs queued and jobs done.
    pushed: AtomicU64,
    dropped: AtomicU64,
    done: AtomicU64,
    /// Every write takes the next number.
    clock: AtomicU64,
    bad: OnceLock<String>,
}
impl Sim {
    /// `kind`: old (a copy is out of date), owner (a conversion into another texture's handle), lost (storage).
    fn fail(&self, kind: &str, what: String) { let _ = self.bad.set(format!("{kind}: {what}")); }
    fn push(&self, j: Job) {
        let mut q = self.queue.q.lock().unwrap();
        q.push_back(j);
        self.pushed.fetch_add(1, SeqCst);
        self.queue.cv.notify_one();
    }
    fn jitter(&self) {
        let r = self.rng.fetch_add(0x9e37_79b9, SeqCst);
        match (r ^ r >> 15) % 16 { 0 => std::thread::yield_now(), 1 => std::thread::sleep(Duration::from_micros(30)), _ => {} }
    }
    fn run_convert(&self, ranges: &[Range]) {
        for r in ranges {
            { let mut c = self.copies.lock().unwrap();
              let c = c.entry(r.handle).or_default();
              if c.owner != r.id { self.fail("owner", format!("texture {} converted into handle {} of texture {}", r.id, r.handle, c.owner)); }
              if std::mem::take(&mut c.released) { c.parts.clear(); } }
            let mut at = r.lo;
            while at < r.hi {
                let va = r.va + at;
                let end = ((va / PART + 1) * PART - r.va).min(r.hi);
                let page = self.table.read().unwrap().get(&(va / GRANULE)).copied();
                if let Some(p) = page {
                    let v = self.pages[p as usize].data[(va % GRANULE / PART) as usize].load(SeqCst);
                    self.copies.lock().unwrap().entry(r.handle).or_default().parts.insert(va / PART, v);
                }
                at = end;
            }
        }
    }
}
struct SimHost(Arc<Sim>);
impl Host for SimHost {
    fn page_at(&self, va: u64) -> u32 { self.0.table.read().unwrap().get(&(va / GRANULE)).copied().unwrap_or(NO_PAGE) }
    fn protect(&self, arm: &[Arm]) {
        if self.0.fault == 1 { return; }
        for a in arm {
            self.0.jitter();
            let mut p = self.0.pages[a.page as usize].prot.lock().unwrap();
            p.armed |= a.parts;
            p.rev += 1;
        }
    }
    fn export(&self, _: &[Export]) { panic!("no surfaces here"); }
    fn convert(&self, ranges: &[Range], why: u32, _: usize) {
        self.0.jitter();
        // Page edits convert on the GPU thread itself, at their place.
        if why == 3 { self.0.run_convert(ranges); return; }
        for r in ranges { self.0.copies.lock().unwrap().entry(r.handle).or_default().queued += 1; }
        self.0.push(Job::Convert(ranges.to_vec()));
    }
    fn release(&self, f: Free) -> bool {
        self.0.jitter();
        let mut c = self.0.copies.lock().unwrap();
        let c = c.entry(f.handle).or_default();
        // The texture may have gone since the owner decided. If its handle means another one now, that one has no storage yet:
        // conversions into it wait for this call.
        if c.queued != 0 { return false; }
        c.released = true;
        self.0.push(Job::Free(f.handle));
        true
    }
    fn drop_parts(&self, r: &[Range]) {
        self.0.jitter();
        self.0.push(Job::Drop(r.to_vec()));
        if COLLECTS.get() { self.0.dropped.fetch_add(r.len() as u64, SeqCst); }
    }
}
type Tm = Shared<u32, SimHost>;
thread_local! { static COLLECTS: std::cell::Cell<bool> = const { std::cell::Cell::new(false) }; }

struct Tex { id: AtomicU32, handle: AtomicU32, va: u64, bytes: u64, mips: Vec<(u64, u64, u32)>, parts: Vec<u16> }

fn write(sim: &Sim, tm: &Tm, page: u32, part: u32) {
    let pg = &sim.pages[page as usize];
    loop {
        let mut p = pg.prot.lock().unwrap();
        if p.armed >> part & 1 == 0 {
            pg.data[part as usize].store((page as u64) << 40 | sim.clock.fetch_add(1, SeqCst), SeqCst);
            return;
        }
        let rev = p.rev;
        drop(p);
        sim.jitter();
        let grant = if sim.fault == 2 { 1 << part } else { tm.touch(page, part) };
        sim.jitter();
        p = pg.prot.lock().unwrap();
        if p.rev == rev || sim.fault == 3 { p.armed &= !(grant as u8); }
    }
}

fn run(fault: u32, secs: f32, seed: u32) -> Result<(u64, u64, u64, u64), String> {
    let sim = Arc::new(Sim {
        pages: (0..PAGES).map(|p| Page { prot: Mutex::new(Prot { armed: 0, rev: 0 }),
                                         data: std::array::from_fn(|_| AtomicU64::new((p as u64) << 40)) }).collect(),
        table: RwLock::default(), queue: Queue::default(), copies: Mutex::default(), fault, rng: AtomicU32::new(seed),
        pushed: AtomicU64::new(0), dropped: AtomicU64::new(0), done: AtomicU64::new(0), clock: AtomicU64::new(1), bad: OnceLock::new(),
    });
    let tm: Arc<Tm> = Arc::new(Shared::new(SimHost(sim.clone())));
    let stop = Arc::new(AtomicBool::new(false));
    let draws = Arc::new(AtomicU64::new(0));
    // The descriptor heap: the mips each texture's descriptors reach. Naming and writing one are one step for the scan.
    let named: Arc<Mutex<[u16; TEXES]>> = Arc::new(Mutex::new([0; TEXES]));
    for g in 0..PAGES as u64 / 2 { sim.table.write().unwrap().insert(VA / GRANULE + g, g as u32); }
    // Small textures that share parts and pages, and larger ones that overlap them.
    let texes: Arc<Vec<Tex>> = Arc::new((0..TEXES as u64).map(|i| {
        let (va, bytes) = if i % 2 == 0 { (VA + i * 5 * 4096, 3 * 4096 + (i % 3) * PART) } else { (VA + i / 2 * GRANULE, GRANULE * (1 + i % 3)) };
        let top = bytes / 4 * 3 / 256 * 256;
        let mips = vec![(0, top, 0), (top, bytes - top, 1)];
        let parts = Shape::new(va, bytes, mips.iter().copied()).part_mips.to_vec();
        Tex { id: AtomicU32::new(0), handle: AtomicU32::new(i as u32 + 1), va, bytes, mips, parts }
    }).collect());
    let add = |i: usize| {
        let t = &texes[i];
        let h = t.handle.load(SeqCst);
        let mut c = sim.copies.lock().unwrap();
        let id = tm.add(Shape::new(t.va, t.bytes, t.mips.iter().copied()), i as u32, h).0;
        let c = c.entry(h).or_default();
        (c.owner, c.released) = (id, false);
        c.parts.clear();
        t.id.store(id, SeqCst);
    };
    for i in 0..TEXES { add(i); }

    let mut th = Vec::new();
    // The GPU.
    { let (sim, tm, texes, draws) = (sim.clone(), tm.clone(), texes.clone(), draws.clone());
      // The number of the last GPU write to each part, as far as the queue has got.
      let mut floor = vec![[0u64; 4]; PAGES];
      th.push(std::thread::spawn(move || loop {
        let job = { let mut q = sim.queue.q.lock().unwrap();
                    loop { if let Some(j) = q.pop_front() { break j; } q = sim.queue.cv.wait(q).unwrap(); } };
        sim.jitter();
        match job {
            Job::Stop => return,
            Job::Convert(r) => {
                sim.run_convert(&r);
                let mut c = sim.copies.lock().unwrap();
                for r in &r { c.get_mut(&r.handle).unwrap().queued -= 1; }
            }
            Job::Free(h) => { let mut c = sim.copies.lock().unwrap(); let c = c.get_mut(&h).unwrap(); if c.released { c.parts.clear(); } }
            Job::Drop(r) => {
                for r in &r {
                    let mut lo = r.lo;
                    while lo < r.hi {
                        // A page edit that ran before this may have made the part again.
                        if sim.fault == 8 || tm.core().given_back(r.id, lo) {
                            sim.copies.lock().unwrap().get_mut(&r.handle).unwrap().parts.remove(&((r.va + lo) / PART));
                        }
                        lo = ((r.va + lo) / PART + 1) * PART - r.va;
                    }
                }
            }
            Job::Write(va) => {
                let page = sim.table.read().unwrap().get(&(va / GRANULE)).copied();
                if let Some(p) = page {
                    let (pg, part) = (&sim.pages[p as usize], (va / PART % 4) as usize);
                    let _one_writer = pg.prot.lock().unwrap();
                    floor[p as usize][part] = sim.clock.fetch_add(1, SeqCst);
                    pg.data[part].store(u64::from(p) << 40 | floor[p as usize][part], SeqCst);
                }
            }
            Job::Map(va, pages) => {
                { let mut t = sim.table.write().unwrap();
                  for (i, &p) in pages.iter().enumerate() {
                      let g = va / GRANULE + i as u64;
                      if p == NO_PAGE { t.remove(&g); } else { t.insert(g, p); }
                  } }
                if sim.fault != 4 { tm.mapped(va, &pages, sim.done.load(SeqCst), 3, 0); }
            }
            Job::Draw(list, noted) => {
                draws.fetch_add(1, SeqCst);
                let (tab, copies) = (sim.table.read().unwrap(), sim.copies.lock().unwrap());
                for (i, handle, mips) in list {
                    let t = &texes[i];
                    for part in t.va / PART..=(t.va + t.bytes - 1) / PART {
                        if t.parts[(part - t.va / GRANULE * 4) as usize] & mips == 0 { continue; }
                        let Some(&page) = tab.get(&(part / 4)) else { continue };
                        let got = copies.get(&handle).and_then(|c| c.parts.get(&part)).copied().unwrap_or(EMPTY);
                        let want = noted[page as usize][part as usize % 4].max(floor[page as usize][part as usize % 4]);
                        if got == EMPTY || got >> 40 != page as u64 || got & ((1 << 40) - 1) < want {
                            sim.fail("old", format!("texture {i} part {part:#x}: page {page} number {want} expected, copy has {got:#x}"));
                        }
                    }
                }
            }
        }
        sim.done.fetch_add(1, SeqCst);
      })); }
    // Guest writers.
    for w in 0..2u32 {
        let (sim, tm, stop) = (sim.clone(), tm.clone(), stop.clone());
        th.push(std::thread::spawn(move || {
            let mut r = seed ^ w.wrapping_mul(77) | 1;
            while !stop.load(SeqCst) {
                r ^= r << 13; r ^= r >> 17; r ^= r << 5;
                let page = (r >> 8) as usize % (PAGES / 2) * 2 + w as usize;
                write(&sim, &tm, page as u32, r >> 4 & 3);
                if r % 7 == 0 { std::thread::sleep(Duration::from_micros(20)); }
            }
        }));
    }
    // Disk reads done: convert early, from another thread.
    { let (tm, texes, stop, sim) = (tm.clone(), texes.clone(), stop.clone(), sim.clone());
      th.push(std::thread::spawn(move || {
        let mut i = 0;
        while !stop.load(SeqCst) {
            i = (i + 7) % TEXES;
            tm.sync(Some(texes[i].id.load(SeqCst)), 2, u64::MAX, 0);
            sim.jitter();
        }
      })); }
    // The scan and the release.
    { let (tm, texes, stop, named, sim) = (tm.clone(), texes.clone(), stop.clone(), named.clone(), sim.clone());
      th.push(std::thread::spawn(move || while !stop.load(SeqCst) {
        COLLECTS.set(true);
        { let _heap = named.lock().unwrap(); tm.core().scan_begin(); }
        for (i, t) in texes.iter().enumerate() {
            let mips = named.lock().unwrap()[i];
            if mips != 0 { tm.core().scan_saw(t.id.load(SeqCst), mips); }
            sim.jitter();
        }
        let queued = sim.pushed.load(SeqCst);
        sim.jitter();
        tm.core().scan_end(true, queued);
        while tm.collect(3, sim.done.load(SeqCst)) != 0 {}
        tm.core().verify();
        std::thread::sleep(Duration::from_micros(200));
      })); }
    // The game's submitting thread: names and drops textures, edits pages, submits.
    let end = Instant::now() + Duration::from_secs_f32(secs);
    let mut r = seed | 1;
    let mut rnd = || { r ^= r << 13; r ^= r >> 17; r ^= r << 5; r };
    while Instant::now() < end && sim.bad.get().is_none() {
        for _ in 0..rnd() % 3 {
            let (i, mips) = (rnd() as usize % TEXES, rnd() as u16 % 4);
            let mut heap = named.lock().unwrap();
            // Fewer mips or none: the old descriptor is overwritten, and nobody says so.
            if mips & !heap[i] != 0 { tm.core().name(texes[i].id.load(SeqCst), mips); }
            heap[i] = mips;
        }
        if rnd() % 16 == 0 {
            // Two textures go and are made again with each other's handles.
            let (i, k) = (rnd() as usize % TEXES, rnd() as usize % TEXES);
            if i != k {
                let mut heap = named.lock().unwrap();
                let drain = || { let n = sim.pushed.load(SeqCst); while sim.done.load(SeqCst) < n { std::thread::yield_now(); } };
                // The game waits for its own work; the owner's conversions may still come after that.
                drain();
                let h = [i, k].map(|x| tm.core().remove(texes[x].id.load(SeqCst)).unwrap());
                if sim.fault != 5 { tm.settle(); drain(); }
                texes[i].handle.store(h[1], SeqCst);
                texes[k].handle.store(h[0], SeqCst);
                for x in [i, k] { add(x); heap[x] = 0; }
            }
        }
        if rnd() % 4 == 0 {
            let (g, n) = (rnd() as u64 % (PAGES as u64 / 2), 1 + rnd() % 3);
            let pages: Vec<u32> = (0..n).map(|_| if rnd() % 4 == 0 { NO_PAGE } else { rnd() % PAGES as u32 }).collect();
            if sim.fault != 6 { tm.core().edit_queued(VA + g * GRANULE, &pages); }
            sim.push(Job::Map(VA + g * GRANULE, pages));
        }
        if rnd() % 2 == 0 {
            let va = VA + u64::from(rnd() % (PAGES as u32 * 2)) * PART;
            sim.push(Job::Write(va));
            tm.wrote_span(va, PART, Writer::Raw, if sim.fault == 7 { 0 } else { sim.pushed.load(SeqCst) });
        }
        let noted: Vec<[u64; 4]> = sim.pages.iter()
            .map(|p| std::array::from_fn(|k| p.data[k].load(SeqCst) & ((1 << 40) - 1))).collect();
        let mut list: Vec<(usize, u32, u16)> = named.lock().unwrap().iter().enumerate().filter(|x| *x.1 != 0)
            .map(|(i, &m)| (i, texes[i].handle.load(SeqCst), m)).collect();
        // A command that uses a texture without a descriptor.
        let direct = (rnd() % 3 == 0).then(|| rnd() as usize % TEXES);
        if let Some(i) = direct {
            tm.core().hold(texes[i].id.load(SeqCst), 3);
            list.push((i, texes[i].handle.load(SeqCst), 3));
        }
        tm.sync(None, 1, 0, 0);
        sim.jitter();
        sim.push(Job::Draw(list, Arc::new(noted)));
        if let Some(i) = direct { tm.core().let_go(texes[i].id.load(SeqCst), 3); }
        while sim.queue.q.lock().unwrap().len() > 64 { std::thread::yield_now(); }
    }
    stop.store(true, SeqCst);
    let gpu = th.remove(0);
    for t in th { t.join().map_err(|_| "a thread panicked".to_string())?; }
    sim.push(Job::Stop);
    gpu.join().map_err(|_| "the GPU thread panicked".to_string())?;
    let s = tm.stats();
    if s.bad_use != 0 { sim.fail("lost", format!("{} named copies had been released", s.bad_use)); }
    // Storage the owner does not know of would never go back.
    for (h, c) in sim.copies.lock().unwrap().iter() {
        let core = tm.core();
        let owned = core.by_handle(*h).is_some_and(|id| core.holds(id));
        if !owned && !c.released && !c.parts.is_empty() { sim.fail("lost", format!("handle {h} has storage nobody owns")); }
    }
    match sim.bad.get() { Some(b) => Err(b.clone()), None => Ok((draws.load(SeqCst), s.converted, s.releases, sim.dropped.load(SeqCst))) }
}

static LOCKS: [std::sync::atomic::AtomicU64; 3] = [const { std::sync::atomic::AtomicU64::new(0) }; 3];   // waits, of those asleep, holds
extern "C" fn count_wait(_: u32, _: u32, _: u32, _: u64, slept: i32) { LOCKS[0].fetch_add(1, SeqCst); LOCKS[1].fetch_add(slept as u64, SeqCst); }
extern "C" fn count_hold(_: u32, _: u32, _: u64) { LOCKS[2].fetch_add(1, SeqCst); }

fn main() {
    // A thread that dies would leave the others waiting.
    std::panic::set_hook(Box::new(|i| { println!("FAIL   {i}"); std::process::exit(1); }));
    let secs: f32 = std::env::args().nth(1).and_then(|s| s.parse().ok()).unwrap_or(5.0);
    let mut bad = false;
    // A third argument: the watched locks, trying for so many us before they sleep. Each wait must be counted.
    if let Some(us) = std::env::args().nth(3).and_then(|s| s.parse::<u32>().ok()) {
        let word = |v| &*Box::leak(Box::new(std::sync::atomic::AtomicU32::new(v))) as *const _;
        lock::hook(Box::leak(Box::new(lock::Hooks { spin: word(us), meter: word(1), wait: count_wait, hold: count_hold })));
    }
    let seed = std::env::args().nth(2).and_then(|s| s.parse().ok()).unwrap_or(12345);
    match run(0, secs, seed) {
        Ok((d, c, r, m)) => {
            println!("ok     threads: {d} submits, {} MiB converted, {r} releases, {m} mip ranges given back", c >> 20);
            if r == 0 || c == 0 || m == 0 { println!("FAIL   threads: nothing was exercised"); bad = true; }
        }
        Err(e) => { println!("FAIL   threads: {e}"); bad = true; }
    }
    if std::env::args().nth(3).is_some() {
        let [w, s, h] = LOCKS.each_ref().map(|x| x.load(SeqCst));
        println!("{}     watched locks: {h} holds, {w} waits, {s} of them asleep", if h > 0 && w > 0 && s <= w { "ok" } else { bad = true; "FAIL" });
    }
    // The test must notice each of these, as what it is.
    for (f, kind, what) in [(1, "old", "conversion without protection"), (2, "old", "a write that is not reported"),
                            (3, "old", "a grant that wins over a newer protection"), (4, "old", "a page edit that is not reported"),
                            (5, "owner", "a handle given to another texture too early"),
                            (6, "old", "a page edit that is not reported before it is queued"),
                            (7, "old", "a GPU write that is reported as done when it is only queued"),
                            (8, "old", "a queued drop that takes storage a page edit has filled again")] {
        match run(f, secs.max(5.0), seed ^ 999 + f) {
            Err(e) if e.starts_with(kind) => println!("ok     planted fault caught: {what} ({e})"),
            Err(e) => { println!("FAIL   planted fault taken for something else: {what} ({e})"); bad = true; }
            Ok(_) => { println!("FAIL   planted fault not caught: {what}"); bad = true; }
        }
    }
    std::process::exit(i32::from(bad));
}
