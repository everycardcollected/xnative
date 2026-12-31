//! Orders of events that can break the owner, each forced step by step. The host stops a chosen thread at a
//! chosen call until the test lets it go; everything else runs at once, as if the GPU were always done.
//! `order_mutants.py` takes every fix out again and requires that the test named after it fails.
#![allow(dead_code)]
#[path = "../../src/core_rs/texmem/core.rs"] pub mod core;
#[path = "../../src/core_rs/texmem/lock.rs"] #[allow(dead_code)] mod lock;
#[path = "../../src/core_rs/texmem/shared.rs"] pub mod shared;
#[path = "../../src/core_rs/texmem/ffi.rs"] pub mod ffi;
use self::core::{Arm, Behind, Export, Free, MayStore, Plan, Range, RowEnd, RowEnded, Shape, Writer, GRANULE, NO_PAGE, PART};
use shared::{Host, Shared, SUBMIT};
use std::collections::{HashMap, HashSet};
use std::sync::{Arc, Condvar, Mutex, mpsc};
use std::thread::spawn;
use std::time::{Duration, Instant};

const CELL: u64 = 4096;
const VA: u64 = 0x6_0000_0000;
const ONE: u32 = 4;
const MAPPED: u32 = 3;

/// A thread that reaches it waits until `go`.
#[derive(Default)]
struct Gate { state: Mutex<(bool, bool)>, cv: Condvar }
impl Gate {
    fn stop(&self) {
        let mut s = self.state.lock().unwrap();
        s.0 = true;
        self.cv.notify_all();
        while !s.1 { s = self.cv.wait(s).unwrap(); }
    }
    fn reached(&self) {
        let s = self.state.lock().unwrap();
        let (s, t) = self.cv.wait_timeout_while(s, Duration::from_secs(5), |s| !s.0).unwrap();
        assert!(!t.timed_out() && s.0, "the thread never got there");
    }
    fn go(&self) { self.state.lock().unwrap().1 = true; self.cv.notify_all(); }
}

#[derive(Copy, Clone, PartialEq)]
enum At { Convert, Export }

#[derive(Default)]
struct World {
    table: HashMap<u64, u32>,           // granule -> page
    mem: HashMap<(u32, u64), u32>,      // (page, cell) -> value
    surface: HashMap<(u32, u64), u32>,  // newest values that are only in a surface
    copy: HashMap<(u32, u64), u32>,     // (handle, address of the cell) -> value
    stored: HashSet<u32>,               // handles with storage
    refuse: HashSet<u32>,
    dropped: u64,
    told: Vec<u32>,                     // one handle for each call of drop_parts and texture
}
impl World {
    fn cell(&self, va: u64) -> Option<(u32, u64)> { Some((*self.table.get(&(va / GRANULE))?, va % GRANULE / CELL)) }
}
#[derive(Clone, Default)]
struct Sim { w: Arc<Mutex<World>>, gate: Arc<Mutex<Option<(At, u32, Arc<Gate>)>>> }
impl Sim {
    /// The next thread at `at` (for texture handle `h` when it converts) stops.
    fn stop_at(&self, at: At, h: u32) -> Arc<Gate> {
        let g = Arc::new(Gate::default());
        *self.gate.lock().unwrap() = Some((at, h, g.clone()));
        g
    }
    fn pass(&self, at: At, h: impl Fn(u32) -> bool) {
        let g = { let mut s = self.gate.lock().unwrap();
                  if s.as_ref().is_some_and(|x| x.0 == at && h(x.1)) { s.take() } else { None } };
        if let Some(g) = g { g.2.stop(); }
    }
    fn fill(&self, va: u64, bytes: u64, val: u32) {
        let mut w = self.w.lock().unwrap();
        for a in (va..va + bytes).step_by(CELL as usize) { let c = w.cell(a).unwrap(); w.mem.insert(c, val); }
    }
    fn surface(&self, va: u64, bytes: u64, val: u32) {
        let mut w = self.w.lock().unwrap();
        for a in (va..va + bytes).step_by(CELL as usize) { let c = w.cell(a).unwrap(); w.surface.insert(c, val); }
    }
    /// The value a texture shows in every cell of [va, va + bytes), or None when they differ or are missing.
    fn shows(&self, h: u32, va: u64, bytes: u64) -> Option<u32> {
        let w = self.w.lock().unwrap();
        let v: Vec<Option<u32>> = (va..va + bytes).step_by(CELL as usize).map(|a| w.copy.get(&(h, a)).copied()).collect();
        if v.iter().all(|x| *x == v[0]) { v[0] } else { None }
    }
    fn stored(&self, h: u32) -> bool { self.w.lock().unwrap().stored.contains(&h) }
}
impl Host for Sim {
    fn page_at(&self, va: u64) -> u32 { self.w.lock().unwrap().table.get(&(va / GRANULE)).copied().unwrap_or(NO_PAGE) }
    fn protect(&self, _: &[Arm]) {}
    fn export(&self, spans: &[Export]) {
        self.pass(At::Export, |_| true);
        let mut w = self.w.lock().unwrap();
        for s in spans {
            for a in (s.va..s.va + s.bytes).step_by(CELL as usize) {
                let Some(c) = w.cell(a) else { continue };
                if let Some(v) = w.surface.remove(&c) { w.mem.insert(c, v); }
            }
        }
    }
    fn convert(&self, ranges: &[Range], _: u32, _: usize) {
        self.pass(At::Convert, |h| ranges.iter().any(|r| r.handle == h));
        let mut w = self.w.lock().unwrap();
        for r in ranges {
            w.stored.insert(r.handle);
            for a in (r.va + r.lo..r.va + r.hi).step_by(CELL as usize) {
                let v = w.cell(a).map(|c| w.mem.get(&c).copied().unwrap_or(0));
                if let Some(v) = v { w.copy.insert((r.handle, a), v); }
            }
        }
    }
    fn release(&self, f: Free) -> bool {
        let mut w = self.w.lock().unwrap();
        if w.refuse.contains(&f.handle) { return false; }
        w.stored.remove(&f.handle);
        w.copy.retain(|k, _| k.0 != f.handle);
        true
    }
    fn drop_parts(&self, r: &[Range]) {
        let mut w = self.w.lock().unwrap();
        for x in r { if w.told.last() != Some(&x.handle) || x.lo == x.hi { w.told.push(x.handle); } }
        w.dropped += r.iter().map(|r| r.hi - r.lo).sum::<u64>();
        w.copy.retain(|k, _| !r.iter().any(|r| r.handle == k.0 && (r.va + r.lo..r.va + r.hi).contains(&k.1)));
    }
}
type Tm = Arc<Shared<u32, Sim>>;

fn new(pages: u32) -> (Sim, Tm) {
    let sim = Sim::default();
    for p in 0..pages { sim.w.lock().unwrap().table.insert(VA / GRANULE + u64::from(p), p); }
    let tm = Arc::new(Shared::new(sim.clone()));
    (sim, tm)
}
/// A texture with one mip per (offset, bytes).
fn tex(tm: &Tm, h: u32, va: u64, mips: &[(u64, u64)]) -> u32 {
    let bytes = mips.iter().map(|m| m.0 + m.1).max().unwrap();
    tm.add(Shape::new(va, bytes, mips.iter().enumerate().map(|(i, m)| (m.0, m.1, i as u32))), h, h).0
}
/// A complete scan that finds these textures; `queued` as in `scan_end`.
fn scan(tm: &Tm, found: &[(u32, u16)], queued: u64) {
    tm.core().scan_begin();
    for &(id, m) in found { tm.core().scan_saw(id, m); }
    tm.core().scan_end(true, queued);
}
fn collect(tm: &Tm, executed: u64) { while tm.collect(1, executed) != 0 {} }
/// Runs `f` on a thread; false when it is not done in time.
fn in_time(ms: u64, f: impl FnOnce() + Send + 'static) -> (bool, mpsc::Receiver<()>) {
    let (tx, rx) = mpsc::channel();
    spawn(move || { f(); let _ = tx.send(()); });
    (rx.recv_timeout(Duration::from_millis(ms)).is_ok(), rx)
}
macro_rules! must { ($c:expr, $($m:tt)*) => { if !$c { return Err(format!($($m)*)); } } }
type Out = Result<(), String>;

/// A texture goes while another thread is about to queue a conversion into it. `settle` says when that has happened.
fn removed_while_planned() -> Out {
    let (sim, tm) = new(2);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    let g = sim.stop_at(At::Convert, 1);
    let t = { let tm = tm.clone(); spawn(move || tm.sync(Some(x), ONE, u64::MAX, 0)) };
    g.reached();
    must!(tm.core().remove(x) == Some(1), "the handle comes back");
    let (early, rx) = { let tm = tm.clone(); in_time(100, move || tm.settle()) };
    g.go();
    must!(!early, "settle returned while a conversion into the handle was still coming");
    must!(rx.recv_timeout(Duration::from_secs(5)).is_ok(), "settle never returned");
    t.join().unwrap();
    Ok(())
}
/// A page edit has planned a conversion that the host does not have yet, and two scans miss the texture meanwhile.
fn edit_against_release() -> Out {
    let (sim, tm) = new(2);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let g = sim.stop_at(At::Convert, 1);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 1);
    let t = { let tm = tm.clone(); spawn(move || tm.mapped(VA, &[1], 100, MAPPED, 0)) };
    g.reached();
    // Both scans read the position before the edit is queued at 101: only the conversion still under way keeps the storage.
    scan(&tm, &[], 100);
    scan(&tm, &[], 100);
    collect(&tm, 100);
    g.go();
    t.join().unwrap();
    must!(sim.stored(1) == tm.core().holds(x), "the host has storage the owner does not know of");
    scan(&tm, &[], 102);
    collect(&tm, 102);
    must!(!sim.stored(1), "the storage never went back");
    Ok(())
}
/// A command uses the texture without a descriptor, and its thread is held up between the conversion and the submit.
fn command_before_submit() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().hold(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    for _ in 0..3 { scan(&tm, &[], 4); }
    collect(&tm, 4);
    must!(sim.stored(1), "released before the command was queued");
    // A scan is under way and has read the position when the command is queued, at 5.
    tm.core().scan_begin();
    tm.core().let_go(x, 1);
    tm.core().scan_end(true, 4);
    scan(&tm, &[], 5);
    collect(&tm, 4);
    scan(&tm, &[], 5);
    collect(&tm, 4);
    must!(sim.stored(1), "released before the command was executed");
    scan(&tm, &[], 5);
    collect(&tm, 5);
    must!(!sim.stored(1), "never released");
    // The same with a page edit behind the command: the command shows the page it was queued with only if its mip counts as used.
    let (sim, tm) = new(4);
    let x = tex(&tm, 1, VA, &[(0, GRANULE), (GRANULE, GRANULE)]);
    sim.fill(VA, 2 * GRANULE, 1);
    tm.core().name(x, 2);
    tm.core().hold(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    for _ in 0..3 { scan(&tm, &[(x, 2)], 4); }
    tm.core().scan_begin();
    tm.core().scan_saw(x, 2);
    tm.core().let_go(x, 1);   // queued at 5
    tm.core().scan_end(true, 4);
    { let mut w = sim.w.lock().unwrap(); w.table.insert(VA / GRANULE, 3); for c in 0..16 { w.mem.insert((3, c), 7); } }
    tm.mapped(VA, &[3], 4, MAPPED, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(7), "the mip of a queued command was left out of a page edit");
    Ok(())
}
/// Scans that run between the hold and the conversion find no descriptor, or one of another mip.
/// A small texture has its own bytes between two surfaces, all in one 16 KiB part. Their pixels are none of its business: it is
/// not behind, not converted again, and a write to its own bytes shows even when a neighbour is drawn right after it.
fn surface_next_door() -> Out {
    let (sim, tm) = new(8);
    let at = VA + CELL;
    let (x, whole) = (tex(&tm, 1, at, &[(0, 256)]), tex(&tm, 2, VA, &[(0, PART)]));
    let (left, right) = (VA, VA + 2 * CELL);
    sim.fill(VA, PART, 1);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let was = tm.stats().converted;
    for q in 1..4 {
        tm.wrote_span(left, CELL, Writer::Surface, q);
        tm.wrote_span(right, CELL + 100, Writer::Surface, q);
        tm.sync(None, SUBMIT, 0, 0);
    }
    must!(tm.stats().behind == 0 && tm.stats().converted == was, "behind={}, {} bytes converted for the neighbours", tm.stats().behind, tm.stats().converted - was);
    tm.mapped(VA, &[0], 3, MAPPED, 0);   // an edit that changes nothing has the texture looked at again
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted == was, "counted as out of date for the neighbours");
    // New bytes of its own, and a neighbour drawn before the next submit.
    sim.fill(at, CELL, 2);
    tm.wrote_span(at, 256, Writer::Raw, 5);
    tm.wrote_span(left, CELL, Writer::Surface, 6);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, at, CELL) == Some(2), "it still shows its old bytes: {:?}", sim.shows(1, at, CELL));
    // The other way round: out of date stays out of date.
    sim.fill(at, CELL, 3);
    tm.wrote_span(at, 256, Writer::Raw, 7);
    for q in 8..11 { tm.wrote_span(right, CELL, Writer::Surface, q); }
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, at, CELL) == Some(3), "counted as up to date for a neighbour's pixels: {:?}", sim.shows(1, at, CELL));
    // A texture over all of the part, made now, does have bytes of the surfaces.
    sim.surface(left, CELL, 9);
    tm.core().name(whole, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(2, left, CELL) == Some(9), "the texture over the surface itself is made from old bytes");
    // One surface over it after all, by one byte.
    tm.wrote_span(at + 100, 1, Writer::Surface, 12);
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().behind == 2, "both have old bytes now: {}", tm.stats().behind);
    // The CPU writes the part, then only a neighbour is drawn.
    tm.wrote_span(VA, PART, Writer::Cpu, 0);
    tm.wrote_span(right, CELL, Writer::Surface, 13);
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().behind == 1, "the surface of before counts again: {}", tm.stats().behind);
    // A page to come: the surface next door is drawn before the edit brings the page.
    tm.core().edit_queued_in_order(VA, &[5]);
    { let mut w = sim.w.lock().unwrap(); for c in 0..16 { w.mem.insert((5, c), 6); } w.table.insert(VA / GRANULE, 5); }
    tm.core().wrote_bytes(5, 1, 0, CELL, Writer::Surface, 14);
    tm.mapped(VA, &[5], 14, MAPPED, 0);
    must!(sim.shows(1, at, CELL) == Some(6) && tm.stats().behind == 1, "after the edit: {:?}, behind={}", sim.shows(1, at, CELL), tm.stats().behind);
    Ok(())
}
/// The host leaves out conversions whose page went before they ran, and says so. None may pass for converted, and each is made up for
/// when a page comes back, whether the edit was announced or not.
fn left_out_and_made_up() -> Out {
    for announced in [0, 1, 2] {
        let (sim, tm) = new(2);
        tm.core().count_levels();
        sim.fill(VA, 2 * GRANULE, 1);
        let x = tex(&tm, 1, VA, &[(0, 2 * GRANULE)]);
        let say = |pages: &[u32]| match announced { 0 => {} 1 => tm.core().edit_queued(VA, pages), _ => tm.core().edit_queued_in_order(VA, pages) };
        tm.core().name(x, 1);
        tm.sync(None, SUBMIT, 0, 0);
        say(&[NO_PAGE]);
        sim.w.lock().unwrap().table.remove(&(VA / GRANULE));
        tm.mapped(VA, &[NO_PAGE], 1, MAPPED, 0);
        tm.core().frame3d(7);
        // Two levels of one part, then the next part: three conversions of one plan.
        let told = tm.core().left_out(1, VA + PART, 1);
        must!(told == Some((x, true, false, true)), "way {announced}: {told:?}");
        tm.core().left_out(1, VA + PART + 9, 1);
        let told = tm.core().left_out(1, VA + 2 * PART, PART);
        must!(told == Some((x, true, false, true)), "way {announced}, the second: {told:?}");
        tm.sync(None, SUBMIT, 0, 0);
        let s = tm.stats();
        must!((s.left_out_named, s.left_out_wrong, s.left_out_made, s.left_out_gone, s.left_out_owed) == (3, 0, 0, 2, 0), "way {announced}, without a page: {s:?}");
        must!((s.left_row_same, s.left_row_open, s.left_row_max) == (0, 1, 0), "way {announced}, no 3D frame has ended: {s:?}");
        tm.core().frame3d(10);
        let s = tm.stats();
        must!((s.left_row_open, s.left_row, s.left_row_frames) == (1, [[0, 1], [0, 0]], [[0, 3], [0, 0]]), "way {announced}, open: {s:?}");
        // The same page as before, with the same bytes and no write reported.
        say(&[0]);
        sim.w.lock().unwrap().table.insert(VA / GRANULE, 0);
        sim.w.lock().unwrap().copy.clear();
        tm.mapped(VA, &[0], 2, MAPPED, 0);
        tm.sync(None, SUBMIT, 0, 0);
        let s = tm.stats();
        must!((s.left_out_made, s.left_out_gone, s.left_out_owed) == (2, 0, 0) && sim.shows(1, VA, GRANULE) == Some(1), "way {announced}, never made up for: {s:?}");
        let e = tm.core().rows_ended();
        must!(e == [RowEnded { id: x, handle: 1, frames: 3, never: true, how: RowEnd::Filled }], "way {announced}: {e:?}");
        must!((s.left_row_open, s.left_row, s.left_row_frames, s.left_row_max) == (0, [[0, 1], [0, 0]], [[0, 3], [0, 0]], 3), "way {announced}, planned again: {s:?}");
        // Converted for good now. The page goes, and what a second plan of a new page brings is left out: it has the bytes of before.
        for (page, at) in [(NO_PAGE, 3), (0, 4)] {
            say(&[page]);
            if page == NO_PAGE { sim.w.lock().unwrap().table.remove(&(VA / GRANULE)); } else { sim.w.lock().unwrap().table.insert(VA / GRANULE, page); }
            tm.mapped(VA, &[page], at, MAPPED, 0);
            tm.sync(None, SUBMIT, 0, 0);
        }
        say(&[NO_PAGE]);
        sim.w.lock().unwrap().table.remove(&(VA / GRANULE));
        tm.mapped(VA, &[NO_PAGE], 5, MAPPED, 0);
        tm.core().left_out(1, VA + PART, 1);
        let told = tm.core().left_out(1, VA + PART + 9, 1);
        must!(told == Some((x, true, false, false)), "way {announced}, filled before: {told:?}");
        tm.core().frame3d(12);
        tm.core().remove(x);
        let (s, e) = (tm.stats(), tm.core().rows_ended());
        must!(e == [RowEnded { id: x, handle: 1, frames: 2, never: false, how: RowEnd::Removed }] && s.left_row == [[1, 1], [0, 0]] && s.left_row_open == 0, "way {announced}, removed: {e:?} {s:?}");
    }
    // What the counters are for: one left out although nobody has said that the page is gone.
    let (sim, tm) = new(2);
    tm.core().count_levels();
    sim.fill(VA, GRANULE, 1);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.core().left_out(1, VA, PART) == Some((x, true, true, true)) && tm.core().left_out(77, VA, PART).is_none(), "a wrong one is not seen");
    let s = tm.stats();
    must!((s.left_out_wrong, s.left_out_owed) == (1, 1), "a wrong one is not counted: {s:?}");
    // Nothing names it for a while, then something does again: only the frames it is named count.
    let (sim, tm) = new(2);
    tm.core().count_levels();
    sim.fill(VA, GRANULE, 1);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    sim.w.lock().unwrap().table.remove(&(VA / GRANULE));
    tm.mapped(VA, &[NO_PAGE], 1, MAPPED, 0);
    tm.core().left_out(1, VA, PART);
    tm.core().frame3d(2);
    for _ in 0..2 { tm.core().scan_begin(); tm.core().scan_end(true, 1); }
    tm.core().frame3d(50);
    tm.core().name(x, 1);
    tm.core().frame3d(55);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 0);
    tm.mapped(VA, &[0], 2, MAPPED, 0);
    tm.sync(None, SUBMIT, 0, 0);
    let e: Vec<_> = tm.core().rows_ended().iter().map(|e| (e.frames, e.how)).collect();
    must!(e == [(2, RowEnd::Unnamed), (5, RowEnd::Filled)], "named, not named, named: {e:?}");
    Ok(())
}
/// How often a named copy stays behind a surface for more than one frame, by reason.
fn behind_for_frames() -> Out {
    let (sim, tm) = new(4);
    sim.fill(VA, 4 * GRANULE, 1);
    let (x, y) = (tex(&tm, 1, VA, &[(0, GRANULE)]), tex(&tm, 2, VA + GRANULE, &[(0, GRANULE)]));
    tm.core().name(x, 1);
    tm.core().name(y, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let count = || { let s = tm.stats(); (s.left_long, s.left_frames) };
    must!(tm.core().same_surface(y), "it is named");
    tm.wrote_span(VA, 2 * GRANULE, Writer::Surface, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().frame();
    must!(count() == ([0, 0], [0, 0]), "one frame does not count: {:?}", count());
    tm.wrote_span(VA, 2 * GRANULE, Writer::Surface, 2);   // drawn again: still the same time behind
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().frame();
    tm.core().frame();
    must!(count() == ([1, 1], [3, 3]), "both are behind now: {:?}", count());
    must!(tm.core().left_longer(9) == [(x, false), (y, true)] && tm.core().left_longer(9).is_empty(), "told once each");
    let open: Vec<_> = tm.core().lefts_open().iter().map(|e| (e.id, e.va, e.frames)).collect();
    must!(open == [(x, VA, 3), (y, VA + GRANULE, 3)], "still behind: {open:?}");
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);   // x takes the bytes
    scan(&tm, &[(x, 1)], 1);       // nothing names y any more
    for _ in 0..5 { tm.core().frame(); }
    must!(count() == ([1, 1], [3, 3]), "it goes on counting: {:?}", count());
    tm.wrote_span(VA, GRANULE, Writer::Surface, 3);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().frame();
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(count() == ([1, 1], [3, 3]), "one frame counted when it ended: {:?}", count());
    // Named when they end, also the one that a scan ends; the last stretch was too short.
    must!(tm.core().lefts_open().is_empty(), "nothing is behind any more");
    let mut e = tm.core().lefts_ended(1);
    must!(e.len() == 1, "no more than asked for");
    e.extend(tm.core().lefts_ended(64));   // what was over comes with the next call
    let e: Vec<_> = e.iter().map(|e| (e.id, e.va, e.bytes, e.from, e.frames, e.how)).collect();
    must!(e == [(x, VA, GRANULE, 1, 3, RowEnd::Filled), (y, VA + GRANULE, GRANULE, 1, 3, RowEnd::Unnamed)] && tm.core().lefts_ended(64).is_empty(), "ended: {e:?}");
    Ok(())
}
/// A barrier has a surface's bytes brought home. The report that the work which drew them has ended comes on another thread, and may be in
/// before the next sync: the copy must take the bytes from memory all the same. `draws`: what the surface got since, 0 = the report was
/// only late. That is never taken for up to date: it is converted once more when those bytes are home.
fn late_report_after_home() -> Out {
    for (before, draws) in [(true, 0), (false, 0), (true, 3), (false, 3)] {
        let way = format!("report before the conversion: {before}, drawn since: {draws}");
        let (sim, tm) = new(4);
        sim.fill(VA, GRANULE, 1);
        let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
        tm.core().name(x, 1);
        tm.sync(None, SUBMIT, 0, 0);
        tm.wrote_span(VA, GRANULE, Writer::Surface, 1);   // drawn
        tm.sync(None, SUBMIT, 0, 0);
        must!(sim.shows(1, VA, GRANULE) == Some(1), "{way}: it stays as it is while the surface has the newest bytes");
        sim.fill(VA, GRANULE, 2);
        tm.wrote_span(VA, GRANULE, Writer::Cpu, 0);       // home
        if !before { tm.sync(None, SUBMIT, 0, 0); }
        tm.wrote_span(VA, GRANULE, Writer::Surface, if draws != 0 { 2 } else { 1 });
        tm.sync(None, SUBMIT, 0, 0);
        must!(sim.shows(1, VA, GRANULE) == Some(2), "{way}: it still shows its old bytes: {:?}", sim.shows(1, VA, GRANULE));
        must!(tm.stats().behind == 1, "{way}: it passes for up to date although a surface claims newer bytes");
        let was = tm.stats().converted;
        tm.wrote_span(VA, GRANULE, Writer::Surface, 3);   // nothing new in memory
        tm.sync(None, SUBMIT, 0, 0);
        must!(tm.stats().converted == was, "{way}: converted again although memory has nothing new");
        if draws != 0 { sim.fill(VA, GRANULE, draws); }
        tm.wrote_span(VA, GRANULE, Writer::Cpu, 0);       // home again
        tm.sync(None, SUBMIT, 0, 0);
        let want = if draws != 0 { draws } else { 2 };
        must!(sim.shows(1, VA, GRANULE) == Some(want) && tm.stats().behind == 0, "{way}: what was drawn since does not show: {:?}, behind {}", sim.shows(1, VA, GRANULE), tm.stats().behind);
    }
    // Out of date, a neighbour is drawn in the same part, and then comes the report: the neighbour does not make it up to date.
    let (sim, tm) = new(4);
    let at = VA + CELL;
    let x = tex(&tm, 1, at, &[(0, 256)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    sim.fill(at, CELL, 2);
    tm.wrote_span(at, 256, Writer::Cpu, 0);
    tm.wrote_span(VA, CELL, Writer::Surface, 1);
    tm.wrote_span(at, 256, Writer::Surface, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, at, CELL) == Some(2), "beside a neighbour it still shows its old bytes: {:?}", sim.shows(1, at, CELL));
    Ok(())
}
fn scan_during_hold() -> Out {
    let (sim, tm) = new(4);
    let (x, y) = (tex(&tm, 1, VA, &[(0, GRANULE), (GRANULE, GRANULE)]), tex(&tm, 2, VA + 2 * GRANULE, &[(0, GRANULE)]));
    sim.fill(VA, 4 * GRANULE, 9);
    tm.core().hold(x, 3);
    tm.core().hold(y, 1);
    for _ in 0..3 { scan(&tm, &[(x, 2)], 4); }
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(9), "the mip only the command uses was not converted");
    must!(sim.shows(2, VA + 2 * GRANULE, GRANULE) == Some(9), "the texture only the command uses was not converted");
    tm.core().let_go(x, 3);
    tm.core().let_go(y, 1);
    for _ in 0..3 { scan(&tm, &[(x, 2)], 5); }
    collect(&tm, 5);
    must!(!sim.stored(2), "never released");
    Ok(())
}
/// Only one mip loses its descriptor; an edit with a draw behind it still needs the mip.
fn mip_of_queued_work() -> Out {
    let (sim, tm) = new(4);
    let x = tex(&tm, 1, VA, &[(0, GRANULE), (GRANULE, GRANULE)]);
    sim.fill(VA, 2 * GRANULE, 1);
    tm.core().name(x, 3);
    tm.sync(None, SUBMIT, 0, 0);
    // Queued at 10: the edit, then a draw of mip 0. The descriptor of mip 0 goes, the one of mip 1 stays.
    scan(&tm, &[(x, 2)], 10);
    { let mut w = sim.w.lock().unwrap(); w.table.insert(VA / GRANULE, 3); for c in 0..16 { w.mem.insert((3, c), 7); } }
    tm.mapped(VA, &[3], 9, MAPPED, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(7), "the queued draw reads the old page: {:?}", sim.shows(1, VA, GRANULE));
    // Once that work is executed the mip is left alone.
    { let mut w = sim.w.lock().unwrap(); w.table.insert(VA / GRANULE, 0); }
    tm.mapped(VA, &[0], 11, MAPPED, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(7), "converted a mip nothing can reach");
    Ok(())
}
/// A descriptor is copied behind our back from a slot the scan has yet to read to one it has read: the scan misses it. Work
/// queued at 15 uses it, then it is overwritten, and the scan that ends at 20 misses it too.
fn used_between_two_scans() -> Out {
    let (sim, tm) = new(4);
    let (x, y) = (tex(&tm, 1, VA, &[(0, GRANULE)]), tex(&tm, 2, VA + GRANULE, &[(0, GRANULE), (GRANULE, GRANULE)]));
    for (id, m) in [(x, 1), (y, 3)] { tm.core().name(id, m); }
    tm.sync(None, SUBMIT, 0, 0);
    let dropped = || sim.w.lock().unwrap().dropped;
    for q in [10, 20] { scan(&tm, &[(y, 2)], q); collect(&tm, 14); }
    scan(&tm, &[(y, 2)], 30);
    collect(&tm, 14);
    must!(sim.stored(1), "the storage went before the work of 15 was done");
    must!(dropped() == 0, "a mip went before the work of 15 was done");
    scan(&tm, &[(y, 2)], 40);
    collect(&tm, 20);
    must!(!sim.stored(1) && dropped() == GRANULE, "waits for work queued after the second scan");
    Ok(())
}
/// Mips nothing names give their storage back while the copy stays, and only the bytes that changed are new when they return.
fn mips_go_back() -> Out {
    let (sim, tm) = new(4);
    // Mip 1 ends in the 16 KiB part where mip 2 begins.
    let mips = [(0, GRANULE), (GRANULE, PART + PART / 2), (GRANULE + PART + PART / 2, PART / 2)];
    let (x, y) = (tex(&tm, 1, VA, &mips), tex(&tm, 2, VA + 2 * GRANULE, &mips));
    tm.core().keep_whole(y);
    sim.fill(VA, 4 * GRANULE, 1);
    for id in [x, y] { tm.core().name(id, 7); }
    tm.sync(None, SUBMIT, 0, 0);
    let dropped = || sim.w.lock().unwrap().dropped;
    scan(&tm, &[(x, 4), (y, 4)], 10);
    collect(&tm, 10);
    must!(dropped() == 0, "after one scan");
    scan(&tm, &[(x, 4), (y, 4)], 20);
    collect(&tm, 19);
    must!(dropped() == 0, "work queued before the second scan may still use them");
    scan(&tm, &[(x, 4), (y, 4)], 30);
    collect(&tm, 20);
    must!(dropped() == GRANULE + PART, "{} bytes went back", dropped());
    must!(sim.shows(1, VA + mips[2].0, mips[2].1) == Some(1), "the mip in use lost its bytes");
    // They come back; one part was written meanwhile.
    tm.touch(0, 0);
    sim.fill(VA, PART, 2);
    tm.core().name(x, 7);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(2) && sim.shows(1, VA + PART, GRANULE - PART + mips[1].1) == Some(1), "wrong bytes after they came back");
    let s = tm.stats();
    must!((s.refilled, s.trimmed, s.bad_use) == (GRANULE, GRANULE + PART, 0), "refilled {} trimmed {} bad_use {}", s.refilled, s.trimmed, s.bad_use);
    // A scan finds a mip that nobody named since its storage went.
    for q in [40, 50] { scan(&tm, &[(x, 4)], q); }
    collect(&tm, 50);
    scan(&tm, &[(x, 1)], 60);
    must!(tm.stats().bad_use == 1, "a mip used after its storage went is not counted");
    Ok(())
}
/// A GPU write behind a queued page edit lands on the page the edit brings, which another texture shows already.
fn write_behind_edit() -> Out {
    let (sim, tm) = new(4);
    let (x, y) = (tex(&tm, 1, VA, &[(0, GRANULE)]), tex(&tm, 2, VA + 3 * GRANULE, &[(0, GRANULE)]));
    tm.core().name(x, 1);
    tm.core().name(y, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued(VA, &[3]);
    tm.wrote_span(VA, GRANULE, Writer::Raw, 6);
    must!(tm.core().claim_ver(y, 0).is_none(), "a texture over the new page counts as up to date");
    must!(tm.core().claim_ver(x, 0).is_none(), "the texture itself counts as up to date");
    tm.sync(None, SUBMIT, 0, 0);
    // The edit is executed: the write is still to come.
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 3);
    tm.mapped(VA, &[3], 4, MAPPED, 0);
    sim.fill(VA, GRANULE, 8);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(8), "made at the edit, before the write, and it counts as up to date");
    must!(tm.core().pages_to_come(VA).count() == 0, "the edit is still remembered");
    Ok(())
}
/// A GPU write to a page that a queued edit will put under a texture.
fn write_to_page_to_come() -> Out {
    let (sim, tm) = new(4);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued(VA, &[3]);
    tm.wrote_span(VA + 3 * GRANULE, PART, Writer::Raw, 6);
    must!(tm.core().claim_ver(x, 0).is_none(), "work behind both would show the texture without the write");
    must!(tm.core().claim_ver(x, 1).is_some(), "a part the write does not touch is converted for nothing");
    // The same for textures without a page there until the edit: one that exists, and one made just now.
    sim.w.lock().unwrap().table.remove(&(VA / GRANULE + 1));
    let y = tex(&tm, 2, VA + GRANULE, &[(0, GRANULE)]);
    tm.core().name(y, 1);
    tm.core().edit_queued(VA + GRANULE, &[2]);
    tm.wrote_span(VA + 2 * GRANULE, GRANULE, Writer::Raw, 8);
    let z = tex(&tm, 3, VA + GRANULE, &[(0, GRANULE)]);
    tm.core().name(z, 1);
    let at = tm.stats().converted;
    tm.sync(Some(y), ONE, 0, 0);
    tm.sync(Some(z), ONE, 0, 0);
    must!(tm.stats().converted - at == 2 * GRANULE, "not converted behind the edit and the write");
    // A mip that nothing names when the write is reported, and that gets a descriptor before the edit.
    let m = tex(&tm, 4, VA + GRANULE, &[(0, PART), (PART, PART)]);
    tm.core().name(m, 2);
    tm.sync(Some(m), ONE, 0, 0);
    tm.core().name(m, 1);
    let at = tm.stats().converted;
    tm.sync(Some(m), ONE, 0, 0);
    must!(tm.stats().converted - at == PART, "a mip named later is not converted behind the edit and the write");
    // The edit comes, and brings the page that is there already.
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued(VA, &[0]);
    tm.mapped(VA, &[0], 4, MAPPED, 0);
    sim.fill(VA, PART, 7);
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.core().claim_ver(x, 0).is_some(), "a texture that waited for an edit is never up to date again");
    // And when no submit came in between.
    tm.core().edit_queued(VA, &[0]);
    tm.wrote_span(VA, PART, Writer::Raw, 9);
    tm.mapped(VA, &[0], 9, MAPPED, 0);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(7) && tm.core().claim_ver(x, 0).is_some(), "a texture that waited for an edit is never up to date again");
    Ok(())
}
/// The same with another edit of the same address in between, which must not make the texture count as up to date.
fn write_behind_two_edits() -> Out {
    let (sim, tm) = new(5);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued(VA, &[2]);
    tm.core().edit_queued(VA, &[3]);
    tm.wrote_span(VA + 3 * GRANULE, GRANULE, Writer::Raw, 6);
    { let mut w = sim.w.lock().unwrap(); w.table.insert(VA / GRANULE, 2); for c in 0..16 { w.mem.insert((2, c), 5); } }
    tm.mapped(VA, &[2], 3, MAPPED, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(5), "work between the two edits shows the wrong page");
    let at = tm.stats().converted;
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted - at == GRANULE, "not converted behind the second edit and the write");
    Ok(())
}
/// A part whose page a queued edit takes away is not converted behind that edit, and its storage goes back.
fn write_before_unmap() -> Out {
    let (sim, tm) = new(2);
    let x = tex(&tm, 1, VA, &[(0, 2 * GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued_in_order(VA, &[NO_PAGE]);
    tm.wrote_span(VA, 2 * GRANULE, Writer::Cpu, 0);
    let at = tm.stats().converted;
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted - at == GRANULE && tm.stats().before_unmap == 0, "converted from an address without a page");
    sim.w.lock().unwrap().table.remove(&(VA / GRANULE));
    tm.mapped(VA, &[NO_PAGE], 4, MAPPED, 0);
    must!(sim.w.lock().unwrap().dropped == GRANULE, "the storage of the part did not go back");
    // A part that waits for a page edit and a write behind it, and is unmapped after both: this work finds no page.
    let (_sim, tm) = new(4);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued_in_order(VA, &[3]);
    tm.wrote_span(VA + 3 * GRANULE, GRANULE, Writer::Raw, 6);
    tm.core().edit_queued_in_order(VA, &[NO_PAGE]);
    let at = tm.stats().converted;
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted == at, "converted behind the unmap");
    Ok(())
}

/// The same with an edit whose order is not promised: work submitted behind it runs before it.
fn work_overtakes_unmap() -> Out {
    let (sim, tm) = new(2);
    let x = tex(&tm, 1, VA, &[(0, 2 * GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().edit_queued(VA, &[NO_PAGE]);
    sim.fill(VA, 2 * GRANULE, 9);
    tm.wrote_span(VA, 2 * GRANULE, Writer::Cpu, 0);
    // The host leaves out a conversion only when all of its pages are gone, so each page has its own.
    let mut p = Plan::default();
    tm.core().plan(u64::MAX, &mut p);
    let got: Vec<(u64, u64)> = p.ranges.iter().map(|r| (r.lo, r.hi)).collect();
    must!(got == [(0, GRANULE), (GRANULE, 2 * GRANULE)], "conversions of a sync: {got:?}");
    sim.convert(&p.ranges, 0, 0);
    tm.core().handed(&p.ranges);
    must!(sim.shows(1, VA, 2 * GRANULE) == Some(9), "work that overtakes the unmap reads old bytes");
    must!(tm.stats().before_unmap == GRANULE, "{} bytes counted", tm.stats().before_unmap);
    let mut list = Vec::new();
    let token = tm.may_store(&[MayStore { va: VA, bytes: 2 * GRANULE, tag: 1 }], 9, &mut list).unwrap();
    must!(of(&list) == [(1, 0, GRANULE), (1, GRANULE, 2 * GRANULE)], "conversions behind stores: {:?}", of(&list));
    tm.core().stored(token, &[], true);
    // The unmap voids the part, and only that one.
    sim.w.lock().unwrap().table.remove(&(VA / GRANULE));
    tm.mapped(VA, &[NO_PAGE], 4, MAPPED, 0);
    must!(sim.w.lock().unwrap().dropped == GRANULE, "the storage of the part did not go back");
    must!(tm.core().claim_ver(x, 0).is_none() && tm.core().claim_ver(x, 4).is_some(), "the wrong part counts as up to date");
    Ok(())
}
/// A page edit makes a conversion run ahead of a GPU write to another page of the same texture.
fn edit_ahead_of_write() -> Out {
    let (sim, tm) = new(4);
    let x = tex(&tm, 1, VA, &[(0, 2 * GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.wrote_span(VA + GRANULE, GRANULE, Writer::Raw, 10);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 3);
    tm.mapped(VA, &[3], 4, MAPPED, 0);
    sim.fill(VA + GRANULE, GRANULE, 8);   // the write
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA + GRANULE, GRANULE) == Some(8), "converted ahead of the write, and it counts as up to date");
    Ok(())
}
/// Two textures over the same bytes of a surface; the thread that brings them back is held up.
fn export_before_other_conversion() -> Out {
    let (sim, tm) = new(1);
    let (x, y, z) = (tex(&tm, 1, VA, &[(0, PART)]), tex(&tm, 2, VA, &[(0, PART)]), tex(&tm, 3, VA, &[(0, PART)]));
    sim.fill(VA, PART, 10);
    tm.core().name(z, 1);
    tm.sync(None, SUBMIT, 0, 0);
    sim.surface(VA, PART, 20);
    tm.wrote_span(VA, PART, Writer::Surface, 1);
    tm.core().name(x, 1);
    let g = sim.stop_at(At::Export, 0);
    let a = { let tm = tm.clone(); spawn(move || tm.sync(Some(x), ONE, u64::MAX, 0)) };
    g.reached();
    tm.core().name(y, 1);
    let go = |id| { let tm = tm.clone(); let t = spawn(move || tm.sync(Some(id), ONE, u64::MAX, 0)); std::thread::sleep(Duration::from_millis(50)); t };
    let (c, b) = (go(z), go(y));
    g.go();
    for t in [a, b, c] { t.join().unwrap(); }
    must!(sim.shows(1, VA, PART) == Some(20) && sim.shows(2, VA, PART) == Some(20), "converted before the bytes were back");
    // The one with a standing descriptor was left alone; the bytes are back now, so the next submit takes them.
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(3, VA, PART) == Some(20) && tm.stats().behind == 0, "the standing descriptor was forgotten");
    Ok(())
}
/// A surface is written under a standing descriptor. The copy waits until it is named again; then the next submit takes the
/// bytes, those a page edit had to leave included.
fn surfaces_for_standing_descriptors() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    sim.surface(VA, PART, 20);
    tm.wrote_span(VA, PART, Writer::Surface, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(0) && tm.stats().behind == 1, "taken under a standing descriptor");
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(20) && tm.stats().behind == 0, "left behind, and named again");
    sim.surface(VA, PART, 30);
    tm.wrote_span(VA, PART, Writer::Surface, 2);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(30), "a new write");
    // An edit brings a page whose bytes are in a surface.
    sim.w.lock().unwrap().table.insert(VA / GRANULE + 4, 5);
    sim.surface(VA + 4 * GRANULE, PART, 40);
    tm.wrote_span(VA + 4 * GRANULE, PART, Writer::Surface, 3);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 5);
    tm.mapped(VA, &[5], 3, MAPPED, 0);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(40) && tm.stats().behind == 0, "left behind by the edit");
    let was = tm.stats().converted;
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted == was, "converted again for nothing");
    Ok(())
}
/// A surface ends with the newest bytes and the old engine drops them. Then its page is handed out again: by an edit, or to a texture
/// made there. The core still notes the surface: it asks once, gets nothing, and what the page holds now is right.
fn page_of_a_surface_that_ended() -> Out {
    for edit in [false, true] {
        let (sim, tm) = new(1);
        sim.w.lock().unwrap().table.insert(VA / GRANULE + 4, 5);
        sim.surface(VA + 4 * GRANULE, GRANULE, 20);
        tm.wrote_span(VA + 4 * GRANULE, GRANULE, Writer::Surface, 1);
        sim.w.lock().unwrap().surface.clear();
        let x = if edit {
            let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
            tm.core().name(x, 1);
            tm.sync(None, SUBMIT, 0, 0);
            tm.core().edit_queued(VA, &[5]);
            sim.w.lock().unwrap().table.insert(VA / GRANULE, 5);
            sim.fill(VA, GRANULE, 30);
            tm.mapped(VA, &[5], 1, MAPPED, 0);
            x
        } else {
            sim.fill(VA + 4 * GRANULE, GRANULE, 30);
            tex(&tm, 1, VA + 4 * GRANULE, &[(0, GRANULE)])
        };
        let va = if edit { VA } else { VA + 4 * GRANULE };
        tm.core().name(x, 1);
        tm.sync(None, SUBMIT, 0, 0);
        must!(sim.shows(1, va, GRANULE) == Some(30) && tm.stats().behind == 0, "edit {edit}: shows {:?}", sim.shows(1, va, GRANULE));
        must!(tm.core().armed(5) == 15, "edit {edit}: a CPU store would not be seen");
        let was = tm.stats().converted;
        for _ in 0..3 { tm.sync(None, SUBMIT, 0, 0); }
        must!(tm.stats().converted == was, "edit {edit}: asked for again and again");
    }
    Ok(())
}
/// The old engine still holds the bytes of a surface that has ended. Its part has got newer bytes since, from the CPU or from a GPU write
/// by address: the old ones must not be brought back over them.
fn new_bytes_over_an_ended_surface() -> Out {
    for by in [Writer::Cpu, Writer::Raw] {
        let (sim, tm) = new(1);
        sim.surface(VA, GRANULE, 20);
        tm.wrote_span(VA, GRANULE, Writer::Surface, 1);
        sim.fill(VA, GRANULE, 30);
        tm.wrote_span(VA, GRANULE, by, if by == Writer::Cpu { 0 } else { 2 });
        let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
        tm.core().name(x, 1);
        tm.sync(None, SUBMIT, 0, 0);
        must!(sim.shows(1, VA, GRANULE) == Some(30), "{by:?}: shows {:?}", sim.shows(1, VA, GRANULE));
    }
    Ok(())
}
/// The surface was written before there was a texture over it.
fn surface_before_texture() -> Out {
    let (sim, tm) = new(1);
    sim.fill(VA, GRANULE, 10);
    sim.surface(VA, GRANULE, 20);
    tm.wrote_span(VA, GRANULE, Writer::Surface, 1);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(20), "made from guest bytes older than the surface");
    Ok(())
}
/// Two textures share a part; the first one brings back the part, not only its own bytes.
fn half_a_part_exported() -> Out {
    let (sim, tm) = new(1);
    let (x, y) = (tex(&tm, 1, VA, &[(0, PART / 2)]), tex(&tm, 2, VA + PART / 2, &[(0, PART / 2)]));
    sim.fill(VA, PART, 10);
    sim.surface(VA, PART, 20);
    tm.wrote_span(VA, PART, Writer::Surface, 1);
    for (id, h, va) in [(x, 1, VA), (y, 2, VA + PART / 2)] {
        tm.core().name(id, 1);
        tm.sync(Some(id), ONE, u64::MAX, 0);
        must!(sim.shows(h, va, PART / 2) == Some(20), "texture {h} was made from old bytes");
    }
    Ok(())
}
/// (handle, first byte, end) of conversions behind stores, sorted.
fn of(list: &[Behind]) -> Vec<(u32, u64, u64)> {
    let mut v: Vec<_> = list.iter().map(|b| (b.range.handle, b.range.lo, b.range.hi)).collect();
    v.sort();
    v
}
/// A shader store whose address is known only when its work has ended: the copies over it are converted behind it, those
/// named later at the start of the next work, and all of them count as up to date afterwards. Any other copy does not.
fn store_known_at_the_end() -> Out {
    let (sim, tm) = new(2);
    let ids: Vec<u32> = (1..=4).map(|h| tex(&tm, h, VA, &[(0, GRANULE)])).collect();
    let far = tex(&tm, 5, VA + GRANULE, &[(0, GRANULE)]);
    for &id in ids.iter().chain([&far]) { tm.core().name(id, 1); }
    tm.sync(None, SUBMIT, 0, 0);
    // 3 and 4 go out of use and keep their storage.
    for q in [1, 2] { scan(&tm, &[(ids[0], 1), (ids[1], 1), (far, 1)], q); }
    let what = [MayStore { va: VA + 100, bytes: PART, tag: 7 }, MayStore { va: VA + GRANULE, bytes: PART, tag: 8 }];
    let mut list = Vec::new();
    // Work in the queue may still use them, and in another queue it may wait for these stores.
    must!(tm.may_store(&what, 2, &mut list) == Err(5), "{} conversions fit into 2", list.len());
    tm.mapped(VA + 64 * GRANULE, &[NO_PAGE], 2, MAPPED, 0);
    list.clear();
    must!(tm.may_store(&what, 2, &mut list) == Err(3), "{} conversions fit into 2", list.len());
    list.clear();
    let token = tm.may_store(&what, 3, &mut list).unwrap();
    must!(of(&list) == [(1, 0, 2 * PART), (2, 0, 2 * PART), (5, 0, PART)], "behind the stores: {:?}", of(&list));
    sim.fill(VA, 2 * PART, 6);
    sim.convert(&list.iter().filter(|b| b.tag == 7).map(|b| b.range).collect::<Vec<_>>(), 0, 0);
    // The next work samples 3, which nobody has touched since it was up to date.
    tm.core().name(ids[2], 1);
    tm.sync(None, SUBMIT, 0, 0);
    list.clear();
    // Every submit gets them until one is known to run ahead of all later work.
    for _ in 0..2 { list.clear(); tm.core().catch_up(&mut list); }
    must!(of(&list) == [(3, 0, 2 * PART)] && list[0].token == token && list[0].tag == 7, "at the next start: {list:?}");
    sim.convert(&list.iter().map(|b| b.range).collect::<Vec<_>>(), 0, 0);
    tm.core().caught_up(&list);
    let mut again = Vec::new();
    tm.core().catch_up(&mut again);
    must!(again.is_empty(), "converted twice: {again:?}");
    let was = tm.stats().converted;
    tm.core().stored(token, &[(7, Writer::Raw)], true);
    let good = |id: u32| tm.core().claim_ver(id, 0).is_some() && tm.core().claim_ver(id, 1).is_some();
    must!(good(ids[0]) && good(ids[1]) && good(ids[2]), "a copy converted behind the store counts as out of date");
    must!(!good(ids[3]), "a copy nobody converted counts as up to date");
    must!(good(far), "a tag that was not written made a copy stale");
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted == was, "converted again");
    for h in 1..=3 { must!(sim.shows(h, VA, 2 * PART) == Some(6), "copy {h} shows an old picture"); }
    // Work that was not queued: its token goes back and nothing has changed.
    list.clear();
    let token = tm.may_store(&what, 9, &mut list).unwrap();
    tm.core().stored(token, &[], true);
    must!(good(ids[0]) && good(far), "a token given back made a copy stale");
    // The same for a copy that nobody converted behind the stores.
    let token = tm.may_store(&what, 9, &mut Vec::new()).unwrap();
    let fresh = tex(&tm, 6, VA, &[(0, GRANULE)]);
    tm.core().name(fresh, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.core().stored(token, &[], true);
    must!(good(fresh), "a token given back counts as a store");
    // A copy named later that no submit was told to rely on is out of date after the store.
    let token = tm.may_store(&what, 9, &mut Vec::new()).unwrap();
    tm.core().name(ids[3], 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(good(ids[3]), "not converted by the sync");
    list.clear();
    tm.core().catch_up(&mut list);
    must!(of(&list) == [(4, 0, 2 * PART)], "{:?}", of(&list));
    tm.core().stored(token, &[(7, Writer::Raw)], true);
    must!(good(ids[0]) && !good(ids[3]), "other work may have run before the conversion");
    // Work that failed: nothing behind its stores counts, whatever it reported.
    list.clear();
    let token = tm.may_store(&what, 9, &mut list).unwrap();
    tm.core().stored(token, &[], false);
    must!(!good(ids[0]) && !good(far), "a copy of failed work counts as up to date");
    Ok(())
}
/// A copy written by the CPU between the store and its report is out of date, although it was converted behind the store.
fn write_before_the_report() -> Out {
    let (_, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let token = tm.may_store(&[MayStore { va: VA, bytes: PART, tag: 1 }], 9, &mut Vec::new()).unwrap();
    tm.touch(0, 0);
    tm.core().stored(token, &[(1, Writer::Raw)], true);
    must!(tm.core().claim_ver(x, 0).is_none(), "the CPU's write is lost");
    Ok(())
}
/// Stores before and behind a page edit of the same work land on different pages.
fn stores_around_an_edit() -> Out {
    let (sim, tm) = new(4);
    // x gets page 3 by the edit; y and z show pages 0 and 3 all the time.
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    sim.w.lock().unwrap().table.insert(VA / GRANULE + 8, 0);
    let (y, z) = (tex(&tm, 2, VA + 8 * GRANULE, &[(0, GRANULE)]), tex(&tm, 3, VA + 3 * GRANULE, &[(0, GRANULE)]));
    for id in [x, y, z] { tm.core().name(id, 1); }
    tm.sync(None, SUBMIT, 0, 0);
    let (mut a, mut b) = (Vec::new(), Vec::new());
    let what = [MayStore { va: VA, bytes: GRANULE, tag: 1 }];
    let at_3 = [MayStore { va: VA + 3 * GRANULE, bytes: GRANULE, tag: 1 }];
    let first = tm.may_store(&at_3, 9, &mut a).unwrap();
    must!(of(&a) == [(3, 0, GRANULE)], "before the edit: {:?}", of(&a));
    tm.core().edit_queued_in_order(VA, &[3]);
    let second = tm.may_store(&what, 9, &mut b).unwrap();
    must!(of(&b) == [(1, 0, GRANULE), (3, 0, GRANULE)], "behind the edit: {:?}", of(&b));
    let mut late = Vec::new();
    tm.core().catch_up(&mut late);
    must!(late.is_empty(), "the edit itself converts these: {late:?}");
    // The edit is applied; what it converts is behind the first store.
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 3);
    tm.mapped(VA, &[3], 0, MAPPED, 0);
    tm.core().stored(first, &[(1, Writer::Raw)], true);
    must!(tm.core().claim_ver(x, 0).is_some(), "converted at the edit, behind the store, and it counts as out of date");
    tm.core().stored(second, &[(1, Writer::Raw)], true);
    must!(tm.core().claim_ver(x, 0).is_some() && tm.core().claim_ver(z, 0).is_some(), "converted behind the second store");
    must!(tm.core().claim_ver(y, 0).is_some(), "nobody wrote page 0");
    Ok(())
}
/// An announced edit that other work may overtake, in either direction: the textures are right for both pages.
fn edit_overtaken() -> Out {
    let (sim, tm) = new(4);
    // y and z show pages 0 and 3 all the time; x goes from page 0 to page 3.
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    sim.w.lock().unwrap().table.insert(VA / GRANULE + 8, 0);
    let (y, z) = (tex(&tm, 2, VA + 8 * GRANULE, &[(0, GRANULE)]), tex(&tm, 3, VA + 3 * GRANULE, &[(0, GRANULE)]));
    for id in [y, z] { tm.core().name(id, 1); }
    tm.sync(None, SUBMIT, 0, 0);
    sim.fill(VA, GRANULE, 7);
    tm.wrote_span(VA, GRANULE, Writer::Raw, 0);
    // Work submitted behind the edit runs before it: it reads x at the old page.
    let first = tm.may_store(&[MayStore { va: VA + 3 * GRANULE, bytes: GRANULE, tag: 1 }], 9, &mut Vec::new()).unwrap();
    tm.core().edit_queued(VA, &[3]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, GRANULE) == Some(7), "the old page was not converted");
    // A store of that work lands on either page. So does x for the store announced before the edit.
    let mut late = Vec::new();
    tm.core().catch_up(&mut late);
    tm.core().caught_up(&late);
    must!(of(&late) == [(1, 0, GRANULE)], "the edit may come before the first store: {late:?}");
    let mut list = Vec::new();
    tm.may_store(&[MayStore { va: VA, bytes: GRANULE, tag: 1 }], 9, &mut list).unwrap();
    must!(of(&list) == [(1, 0, GRANULE), (2, 0, GRANULE), (3, 0, GRANULE)], "a store on either page: {:?}", of(&list));
    // One named later, with nothing behind the store, does not count as converted behind it because of the edit.
    let w = tex(&tm, 4, VA, &[(0, GRANULE)]);
    tm.core().name(w, 1);
    tm.sync(None, SUBMIT, 0, 0);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 3);
    tm.mapped(VA, &[3], 0, MAPPED, 0);
    tm.core().stored(first, &[(1, Writer::Raw)], true);
    must!(tm.core().claim_ver(x, 0).is_none() && tm.core().claim_ver(w, 0).is_none(), "the edit may have run before the store");
    must!(tm.core().claim_ver(z, 0).is_some(), "converted behind the store, at the same page all the time");
    // An edit announced after a store runs before it: the store lands on the page of the edit, half of it in use.
    let (_sim, tm) = new(8);
    let y = tex(&tm, 1, VA + 4 * GRANULE, &[(0, GRANULE)]);
    tm.core().name(y, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let token = tm.may_store(&[MayStore { va: VA + PART, bytes: 2 * GRANULE, tag: 1 }], 9, &mut Vec::new()).unwrap();
    tm.core().edit_queued(VA + 2 * GRANULE, &[4]);
    let mut late = Vec::new();
    tm.core().catch_up(&mut late);
    must!(of(&late) == [(1, 0, PART)], "work behind the edit: {late:?}");
    tm.mapped(VA + 2 * GRANULE, &[4], 0, MAPPED, 0);
    tm.core().stored(token, &[(1, Writer::Raw)], true);
    must!(tm.core().claim_ver(y, 0).is_none(), "nobody saw the store on the page of the edit");
    must!(tm.core().claim_ver(y, 1).is_some(), "the store did not reach this part");
    Ok(())
}
/// Mips that went out of use at different times: the older one does not wait for work that only knew the newer one.
fn older_mip_goes_first() -> Out {
    let (sim, tm) = new(3);
    let x = tex(&tm, 1, VA, &[(0, GRANULE), (GRANULE, GRANULE), (2 * GRANULE, GRANULE)]);
    tm.core().name(x, 7);
    tm.sync(None, SUBMIT, 0, 0);
    scan(&tm, &[(x, 6)], 10);
    for q in [20, 30] { scan(&tm, &[(x, 4)], q); }
    collect(&tm, 20);
    let dropped = || sim.w.lock().unwrap().dropped;
    must!(dropped() == GRANULE, "{} bytes went back behind position 20", dropped());
    scan(&tm, &[(x, 4)], 40);
    collect(&tm, 30);
    must!(dropped() == 2 * GRANULE, "{} bytes went back behind position 30", dropped());
    Ok(())
}
/// The first mip a texture has to have (`first_mip`), which the host makes it smaller by: never past one that is named, held, used by
/// queued work, or up to date in a part that stays.
fn first_mip_is_safe() -> Out {
    let (_sim, tm) = new(3);
    // Mip 1 ends in a part that mip 2 has too.
    let x = tex(&tm, 1, VA, &[(0, GRANULE), (GRANULE, GRANULE + PART / 2), (2 * GRANULE + PART / 2, PART / 2), (2 * GRANULE + PART, PART)]);
    tm.core().by_level(x);
    let first = |all: bool| tm.core().first_mip(x, !all);
    must!(first(true) == u32::MAX, "nothing is named, and it starts at {}", first(true));
    tm.core().name(x, 0b1000);
    must!(first(false) == 3 && first(true) == 3, "named 3, first {}", first(true));
    tm.core().name(x, 0b1111);
    tm.sync(None, SUBMIT, 0, 0);
    for q in [10, 20, 30] {
        must!(first(true) == 0, "used by work before {q}, first {}", first(true));
        scan(&tm, &[(x, 0b1100)], q);
    }
    collect(&tm, 5);
    must!(first(true) == 0, "its work has not ended, first {}", first(true));
    scan(&tm, &[(x, 0b1100)], 40);   // a collect takes what is due off the list, a scan puts it there again
    collect(&tm, 30);
    must!(first(false) == 2, "only 2 and 3 are in use, first {}", first(false));
    must!(first(true) == 2, "1 has a part with 2, but nothing needs it, first {}", first(true));
    tm.core().hold(x, 1);
    must!(first(true) == 0, "held 0, first {}", first(true));
    tm.core().let_go(x, 1);
    must!(first(true) == 0, "just let go, its work is queued, first {}", first(true));
    Ok(())
}
/// The game unmaps the pages of the finest mip, or never maps any, and later nothing names the mip. No part is left to give back, but
/// a host that keeps the levels in one piece has to hear that it can do without this one.
fn mip_without_pages_goes_too() -> Out {
    for unmap in [true, false] {
        let (sim, tm) = new(2);
        let x = tex(&tm, 1, VA, &[(0, GRANULE), (GRANULE, GRANULE)]);
        let gone = |tm: &Tm| { sim.w.lock().unwrap().table.remove(&(VA / GRANULE)); tm.mapped(VA, &[NO_PAGE], 1, MAPPED, 0); };
        if !unmap { gone(&tm); }
        tm.core().name(x, 0b11);
        tm.sync(None, SUBMIT, 0, 0);
        if unmap { gone(&tm); }
        sim.w.lock().unwrap().told.clear();
        for q in [10, 20] { scan(&tm, &[(x, 0b10)], q); }
        collect(&tm, 19);
        must!(sim.w.lock().unwrap().told.is_empty(), "unmap {unmap}: told while queued work may still use the mip");
        for q in [30, 40, 50] { scan(&tm, &[(x, 0b10)], q); collect(&tm, q - 10); }
        must!(tm.core().first_mip(x, true) == 1, "unmap {unmap}: first {}", tm.core().first_mip(x, true));
        let told = sim.w.lock().unwrap().told.len();
        must!(told == 1, "unmap {unmap}: the host was told {told} times that mip 0 is not needed");
        must!(sim.shows(1, VA + GRANULE, GRANULE) == Some(0), "unmap {unmap}: the mip in use lost its bytes");
    }
    Ok(())
}
/// Two edits queued for one address, both without a page: the parts go back.
fn unmapped_twice() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    for _ in 0..2 { tm.core().edit_queued(VA, &[NO_PAGE]); }
    sim.w.lock().unwrap().table.clear();
    let dropped = || sim.w.lock().unwrap().dropped;
    tm.mapped(VA, &[NO_PAGE], 0, MAPPED, 0);
    must!(dropped() == GRANULE, "{} bytes went back at the first edit", dropped());
    tm.mapped(VA, &[NO_PAGE], 0, MAPPED, 0);
    must!(dropped() == GRANULE, "{} bytes went back", dropped());
    // A page is to come, so the storage stays; then that edit and the next unmap are applied as one.
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    for p in [NO_PAGE, 0, NO_PAGE] { tm.core().edit_queued(VA, &[p]); }
    sim.w.lock().unwrap().table.clear();
    let dropped = || sim.w.lock().unwrap().dropped;
    tm.mapped(VA, &[NO_PAGE], 0, MAPPED, 0);
    must!(dropped() == 0, "a page is to come, {} bytes went back", dropped());
    tm.mapped(VA, &[NO_PAGE], 0, MAPPED, 0);
    must!(dropped() == GRANULE, "{} bytes went back at the merged edit", dropped());
    Ok(())
}
/// A copy is not converted at a page edit, or for a submit, when another edit takes that page away before any work can use
/// it. It is when queued work may use it before the second edit.
fn converted_at_the_last_edit() -> Out {
    for named_first in [false, true] {
        let (sim, tm) = new(1);
        let x = tex(&tm, 1, VA, &[(0, GRANULE)]);
        let set = |p: u32| { let mut w = sim.w.lock().unwrap(); w.table.insert(VA / GRANULE, p); w.mem.insert((p, 0), 100 + p); };
        if named_first { tm.core().name(x, 1); tm.sync(None, SUBMIT, 0, 0); }
        let was = tm.stats().converted;
        for p in [1, 2] { tm.core().edit_queued_in_order(VA, &[p]); }
        if !named_first { tm.core().name(x, 1); }
        tm.sync(None, SUBMIT, 0, 0);
        must!(tm.stats().converted == was, "a submit behind both edits converted from the page of before");
        set(1);
        tm.mapped(VA, &[1], 0, MAPPED, 0);
        must!(sim.shows(1, VA, CELL) == named_first.then_some(101), "at the first edit, named_first = {named_first}: {:?}", sim.shows(1, VA, CELL));
        set(2);
        tm.mapped(VA, &[2], 0, MAPPED, 0);
        must!(sim.shows(1, VA, CELL) == Some(102), "at the last edit: {:?}", sim.shows(1, VA, CELL));
    }
    // Two mips in one part, one named before the edits, one behind them: queued work may use the first.
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART / 2), (PART / 2, PART / 2)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    for p in [1, 2] { tm.core().edit_queued_in_order(VA, &[p]); }
    tm.core().name(x, 2);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 1);
    sim.fill(VA, PART, 55);
    tm.mapped(VA, &[1], 0, MAPPED, 0);
    must!(sim.shows(1, VA, PART) == Some(55), "work between the edits may use the older mip");
    Ok(())
}
/// A submit converts everything named, whatever the budget says.
fn submit_has_no_budget() -> Out {
    let (sim, tm) = new(2);
    for (h, budget) in [(1, 0), (2, PART)] {
        for i in 0..2 { let id = tex(&tm, h * 2 + i, VA + u64::from(i) * GRANULE, &[(0, GRANULE)]); tm.core().name(id, 1); }
        tm.sync(None, SUBMIT, budget, 0);
        must!(sim.stored(h * 2) && sim.stored(h * 2 + 1), "a named texture was left out of date");
    }
    Ok(())
}
/// Conversions of other textures are always on their way somewhere; the release does not wait for them.
fn release_waits_for_nobody() -> Out {
    let (sim, tm) = new(2);
    let (x, y) = (tex(&tm, 1, VA, &[(0, GRANULE)]), tex(&tm, 2, VA + GRANULE, &[(0, GRANULE)]));
    tm.core().name(y, 1);
    tm.sync(None, SUBMIT, 0, 0);
    scan(&tm, &[], 1);
    tm.core().name(x, 1);
    let g = sim.stop_at(At::Convert, 1);
    let t = { let tm = tm.clone(); spawn(move || tm.sync(Some(x), ONE, u64::MAX, 0)) };
    g.reached();
    scan(&tm, &[], 1);
    let (done, _rx) = { let tm = tm.clone(); in_time(2000, move || collect(&tm, 1)) };
    let gone = !sim.stored(2);
    g.go();
    t.join().unwrap();
    must!(done, "the release waited for a conversion of another texture");
    must!(gone, "nothing was released");
    must!(sim.stored(1) && tm.core().holds(x), "the busy one was released");
    Ok(())
}
/// One texture the host always refuses does not keep the others from being offered.
fn refused_one_does_not_block() -> Out {
    let (sim, tm) = new(3);
    for h in 1..=3u32 { let id = tex(&tm, h, VA + u64::from(h - 1) * GRANULE, &[(0, GRANULE)]); tm.core().name(id, 1); }
    tm.sync(None, SUBMIT, 0, 0);
    sim.w.lock().unwrap().refuse.insert(3);
    scan(&tm, &[], 1);
    scan(&tm, &[], 1);
    collect(&tm, 1);
    must!(!sim.stored(1) && !sim.stored(2) && sim.stored(3), "not every texture was offered");
    Ok(())
}
/// Textures that come and go without a full sync leave nothing behind.
fn queue_stays_short() -> Out {
    let (_, tm) = new(0);
    for i in 0..20_000u32 {
        let x = tex(&tm, 1 + i % 8, VA, &[(0, PART)]);
        tm.core().name(x, 1);
        tm.sync(Some(x), ONE, u64::MAX, 0);
        tm.core().remove(x);
    }
    let n = tm.core().queue_len();
    must!(n <= 128, "{n} dead entries are waiting");
    Ok(())
}
/// The first conversion of a large texture with holes takes time in proportion to its size.
fn large_texture_with_holes() -> Out {
    let sim = Sim::default();
    let n = 32768u32;
    for p in (0..n).step_by(2) { sim.w.lock().unwrap().table.insert(VA / GRANULE + u64::from(p), p); }
    let tm: Tm = Arc::new(Shared::new(sim));
    let x = tex(&tm, 1, VA, &[(0, u64::from(n) * GRANULE)]);
    let mut c = tm.core();
    c.name(x, 1);
    let mut plan = self::core::Plan::default();
    let t = Instant::now();
    c.plan_one(x, false, &mut plan);
    let ms = t.elapsed().as_millis();
    must!(plan.ranges.len() == n as usize / 2, "{} ranges", plan.ranges.len());
    must!(ms < 200, "{ms} ms with the lock held");
    Ok(())
}
/// A claim is void once another page was there, even at the same version, and even if the first one is back.
fn claim_after_page_change() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let was = tm.core().claim_ver(x, 0);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 5);
    tm.mapped(VA, &[5], 0, MAPPED, 0);
    let now = tm.core().claim_ver(x, 0);
    must!(was.is_some() && now.is_some() && was != now, "another page: {was:?} then {now:?}");
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 0);
    tm.mapped(VA, &[0], 0, MAPPED, 0);
    let back = tm.core().claim_ver(x, 0);
    must!(back.is_some() && was != back, "the page is back: {was:?} then {back:?}");
    Ok(())
}

/// A surface's write is reported a second time once the queue has passed it. A write by address came in between: the surface has
/// nothing newer, and a standing descriptor shows guest memory.
fn reported_again_after_a_newer_write() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.wrote_span(VA, PART, Writer::Surface, 1);
    sim.fill(VA, PART, 30);
    tm.wrote_span(VA, PART, Writer::Raw, 2);
    tm.wrote_span(VA, PART, Writer::Again, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(30) && tm.stats().behind == 0, "shows {:?}, behind {}", sim.shows(1, VA, PART), tm.stats().behind);
    // Nor does the second report of a write by address take the claim of a surface that was drawn since.
    tm.wrote_span(VA, PART, Writer::Surface, 3);
    sim.fill(VA, PART, 40);
    tm.wrote_span(VA, PART, Writer::Again, 2);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(30) && tm.stats().behind == 1, "the surface lost its claim: shows {:?}", sim.shows(1, VA, PART));
    Ok(())
}
/// A part is left out because a surface has it newer. The CPU's next store there has to reach the owner, so the part is protected.
fn cpu_over_a_part_left_out() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    tm.wrote_span(VA, PART, Writer::Cpu, 0);   // no longer protected
    tm.wrote_span(VA, PART, Writer::Surface, 1);
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().behind == 1, "not left out, so the case tests nothing");
    must!(tm.core().armed(0) & 1 == 1, "a store of the CPU would not be seen");
    sim.fill(VA, PART, 30);
    tm.wrote_span(VA, PART, Writer::Cpu, 0);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(30), "shows {:?}", sim.shows(1, VA, PART));
    Ok(())
}
/// An edit brings a page that a surface has newer. A standing descriptor shows what guest memory has there, never the page before.
fn edit_brings_a_page_of_a_surface() -> Out {
    let (sim, tm) = new(1);
    sim.fill(VA, PART, 10);
    let x = tex(&tm, 1, VA, &[(0, PART)]);
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    sim.w.lock().unwrap().table.insert(VA / GRANULE + 4, 5);
    sim.fill(VA + 4 * GRANULE, PART, 20);
    tm.wrote_span(VA + 4 * GRANULE, PART, Writer::Surface, 1);
    tm.core().edit_queued(VA, &[5]);
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 5);
    tm.mapped(VA, &[5], 1, MAPPED, 0);
    tm.sync(None, SUBMIT, 0, 0);
    must!(sim.shows(1, VA, PART) == Some(20), "shows {:?}", sim.shows(1, VA, PART));
    let was = tm.stats().converted;
    tm.sync(None, SUBMIT, 0, 0);
    must!(tm.stats().converted == was, "converted again for nothing");
    Ok(())
}
/// A page number that no physical page has is refused with a message, and the list of pages does not grow to it.
fn page_number_too_high() -> Out {
    std::panic::set_hook(Box::new(|_| {}));
    let refused = |f: &dyn Fn(&Tm)| {
        let (_sim, tm) = new(1);
        let _x = tex(&tm, 1, VA, &[(0, GRANULE)]);
        let e = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(&tm))).err();
        e.and_then(|e| e.downcast_ref::<String>().cloned()).is_some_and(|m| m.contains("is not below"))
    };
    let write = refused(&|tm| tm.core().wrote(core::PAGES_MAX, 1, Writer::Raw, 1));
    let edit = refused(&|tm| { tm.core().map(VA, &[core::PAGES_MAX], 0); });
    let last = refused(&|tm| tm.core().wrote(core::PAGES_MAX - 1, 1, Writer::Raw, 1));
    let mapped = refused(&|tm| { tm.core().map(VA, &[core::PAGES_MAX - 1], 0); });
    // Only announced: mem has not checked the number yet and will refuse the edit. A write at its address is no reason to end.
    let announced = refused(&|tm| { tm.core().edit_queued(VA, &[core::PAGES_MAX]); tm.wrote_span(VA, PART, Writer::Raw, 1); });
    let _ = std::panic::take_hook();
    must!(write && edit && !last && !mapped && !announced, "write refused: {write}, edit refused: {edit}, the last page refused: {last}, as an edit: {mapped}, a queued edit: {announced}");
    Ok(())
}
/// `covers`: the parts a texture lies on, on its page now and on the page a queued edit brings, until it is removed.
fn covers_follows_the_pages() -> Out {
    let (sim, tm) = new(1);
    let x = tex(&tm, 1, VA, &[(0, PART), (2 * PART, PART)]);
    let at = |page| (0..4).map(|p| tm.core().covers(page, p)).collect::<Vec<_>>();
    let (yes, no) = (vec![true, false, true, false], vec![false; 4]);
    must!(at(0) == yes, "not named yet: {:?}", at(0));
    must!(at(5) == no && at(1 << 20) == no, "pages it is not on");
    tm.core().edit_queued(VA, &[5]);
    must!(at(0) == yes && at(5) == yes, "edit queued: {:?} {:?}", at(0), at(5));
    sim.w.lock().unwrap().table.insert(VA / GRANULE, 5);
    tm.mapped(VA, &[5], 0, MAPPED, 0);
    must!(at(0) == no && at(5) == yes, "moved: {:?} {:?}", at(0), at(5));
    tm.core().remove(x);
    must!(at(5) == no, "removed: {:?}", at(5));
    Ok(())
}

/// The times of a sync: nothing until they are turned on, then every sync and page edit, and a wait where it belongs.
fn times_of_a_sync() -> Out {
    let (sim, tm) = new(2);
    let (x, y) = (tex(&tm, 1, VA, &[(0, GRANULE)]), tex(&tm, 2, VA + GRANULE, &[(0, GRANULE)]));
    tm.core().name(x, 1);
    tm.sync(None, SUBMIT, 0, 0);
    let (n, ns, max) = tm.times.take();
    must!(n == [0; 2] && ns == [[0; 6]; 2] && max == ns, "counted while off");
    tm.times.turn_on();
    tm.core().wrote(0, 1, Writer::Cpu, 0);
    let g = sim.stop_at(At::Convert, 1);
    let a = { let tm = tm.clone(); std::thread::spawn(move || tm.sync(Some(x), 4, u64::MAX, 0)) };
    g.reached();
    tm.core().name(y, 1);
    let b = { let tm = tm.clone(); std::thread::spawn(move || tm.sync(None, SUBMIT, 0, 0)) };
    std::thread::sleep(Duration::from_millis(60));
    g.go();
    a.join().unwrap();
    b.join().unwrap();
    tm.mapped(VA, &[0], 0, MAPPED, 0);
    let (n, ns, max) = tm.times.take();
    const MS: u64 = 1_000_000;
    must!(n == [1, 2], "{n:?} syncs");
    must!(ns[1][4] > 40 * MS && max[1][4] > 40 * MS, "the slow conversion: {ns:?}");
    must!(ns[0][5] > 40 * MS && max[0][5] == ns[0][5], "the wait for it: {ns:?}");
    must!(ns[0][..5].iter().all(|&x| x < 40 * MS) && ns[1][5] < 40 * MS, "in the wrong place: {ns:?}");
    must!(tm.times.take().2 == [[0; 6]; 2], "the longest ones do not start anew");
    Ok(())
}
fn main() {
    let all: &[(&str, fn() -> Out)] = &[
        ("removed_while_planned", removed_while_planned), ("edit_against_release", edit_against_release),
        ("command_before_submit", command_before_submit), ("scan_during_hold", scan_during_hold), ("behind_for_frames", behind_for_frames),
        ("late_report_after_home", late_report_after_home),
        ("surface_next_door", surface_next_door), ("left_out_and_made_up", left_out_and_made_up),
        ("mip_of_queued_work", mip_of_queued_work), ("mips_go_back", mips_go_back),
        ("used_between_two_scans", used_between_two_scans),
        ("write_behind_edit", write_behind_edit), ("write_to_page_to_come", write_to_page_to_come),
        ("write_before_unmap", write_before_unmap), ("work_overtakes_unmap", work_overtakes_unmap), ("write_behind_two_edits", write_behind_two_edits),
        ("edit_ahead_of_write", edit_ahead_of_write),
        ("export_before_other_conversion", export_before_other_conversion), ("surface_before_texture", surface_before_texture),
        ("surfaces_for_standing_descriptors", surfaces_for_standing_descriptors),
        ("page_of_a_surface_that_ended", page_of_a_surface_that_ended),
        ("new_bytes_over_an_ended_surface", new_bytes_over_an_ended_surface),
        ("reported_again_after_a_newer_write", reported_again_after_a_newer_write), ("cpu_over_a_part_left_out", cpu_over_a_part_left_out),
        ("edit_brings_a_page_of_a_surface", edit_brings_a_page_of_a_surface),
        ("half_a_part_exported", half_a_part_exported), ("submit_has_no_budget", submit_has_no_budget),
        ("release_waits_for_nobody", release_waits_for_nobody), ("refused_one_does_not_block", refused_one_does_not_block),
        ("queue_stays_short", queue_stays_short), ("large_texture_with_holes", large_texture_with_holes),
        ("claim_after_page_change", claim_after_page_change),
        ("store_known_at_the_end", store_known_at_the_end), ("write_before_the_report", write_before_the_report),
        ("stores_around_an_edit", stores_around_an_edit), ("edit_overtaken", edit_overtaken), ("older_mip_goes_first", older_mip_goes_first), ("unmapped_twice", unmapped_twice), ("first_mip_is_safe", first_mip_is_safe), ("mip_without_pages_goes_too", mip_without_pages_goes_too),
        ("converted_at_the_last_edit", converted_at_the_last_edit), ("covers_follows_the_pages", covers_follows_the_pages), ("page_number_too_high", page_number_too_high),
        ("times_of_a_sync", times_of_a_sync),
    ];
    let mut bad = 0;
    for (name, f) in all {
        match std::panic::catch_unwind(f).unwrap_or_else(|_| Err("panicked".into())) {
            Ok(()) => println!("ok     {name}"),
            Err(e) => { println!("FAIL   {name}: {e}"); bad += 1; }
        }
    }
    std::process::exit(i32::from(bad != 0));
}
