//! Random runs of the places core against a plain GPU. Judged is only what work reads, which memory is written,
//! and that everything comes back in the end.
//!   model [--from N] [--seeds N] [--fault NAME]      with --fault one rule of the HOST is broken; then runs must fail.
//! Faults in the core itself are planted by mutants.py.
//!
//! The plain GPU: three queues and the async present. Each runs its tickets in order, one step at a time; between them any
//! order goes, except for the waits that `waits` asks for. Memory is one word for each unit of each heap: which texture's
//! bytes are there. A row is a raw ID: heap, offset, bytes. Reading through it gives whatever lies there NOW.
//! The game: descriptor cells that name textures, copied behind the scan's back. A cell that moves while a scan is under way
//! can hide from that scan. It moves at most once in two scans; more than that no number of scans would find.
#[path = "../../src/core_rs/places/core.rs"] #[allow(dead_code)] mod core;
use crate::core::{At, Fill, Filler, Holder, Lease, Places, LINES, STAND_IN, UNIT};
use std::collections::{HashMap, VecDeque};

const HEAP_UNITS: u64 = 16;
const ROWS: usize = 24;
const CELLS: usize = 16;
const PRESENT: usize = LINES - 1;
/// Seeds that found something once: they always run. 444, 7557: storage taken from under work that was handed over between the two scans (fault
/// first-scan). 565, 594, 881: heaps that stay at the end when only one is taken back at a time.
const REGRESSION: &[u64] = &[444, 565, 594, 881, 7557];

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.0;
        z = (z ^ z >> 30).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ z >> 27).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ z >> 31
    }
    fn to(&mut self, n: usize) -> usize { (self.next() % n as u64) as usize }
}

/// A raw Metal ID: it leads to memory, whoever has that memory now. `heap` is the number of the heap object, never used twice.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
struct Raw { heap: usize, at: u64, units: u64 }

#[derive(Clone, Debug)]
enum Op {
    /// Writes some pieces (units) of a texture.
    Fill { to: Raw, tex: u32, pieces: Vec<u32> },
    Patch { row: usize, to: Raw },
    /// A shader reads through a row; any of these textures is right.
    Row { row: usize, want: Vec<u32> },
    /// Work that has the ID itself: a view, a prepared command, the present.
    Direct { from: Raw, tex: u32 },
}
struct Ticket { no: u64, wait: At, ops: VecDeque<Op> }

#[derive(Default)]
struct Tex {
    units: u64,
    lease: Lease,
    rows: Vec<usize>,
    /// Scans in a row that missed it, and the work that was there at the last one that counts.
    misses: u32,
    since: At,
}

struct World {
    rng: Rng, fault: String, places: Places,
    mem: Vec<Option<Vec<u32>>>,            // by heap object
    object: HashMap<u32, usize>,           // the core's heap number -> heap object
    rows: Vec<Option<Raw>>,                // the VIEWS table
    owner: Vec<Option<u32>>,               // the texture a row belongs to
    shows: Vec<Option<u32>>,               // staged: the other texture whose ID is in it, until the patch
    retiring: Vec<bool>,                   // the row is being released
    read: Vec<At>,                         // the last work that reads a row; for patches the core is asked
    tex: HashMap<u32, Tex>, next_tex: u32,
    cells: [Option<u32>; CELLS], moved: [u32; CELLS],
    half: Option<Vec<u32>>, scans: u32,
    open: Option<(usize, u64, Vec<Op>)>, last: u64,
    lines: [VecDeque<Ticket>; LINES], ended: At, handed: At,
    views: Vec<(Lease, Raw, u32, Holder)>, prepared: Vec<(Lease, Raw, u32)>,
    late: u64, miscount: Option<String>, asked: u64,
}

/// Two ways to fill, to show that no rule knows which: all pieces in one step, or each piece by itself in any order.
impl Filler for World {
    fn fill(&mut self, job: &Fill) {
        let (to, tex) = (self.raw(job.lease), job.version as u32);
        let mut pieces = job.pieces.clone();
        if self.rng.to(2) == 0 { return self.op(Op::Fill { to, tex, pieces }); }
        while !pieces.is_empty() {
            let p = pieces.swap_remove(self.rng.to(pieces.len()));
            self.op(Op::Fill { to, tex, pieces: vec![p] });
        }
    }
}

impl World {
    fn new(seed: u64, fault: &str) -> World {
        World { rng: Rng(seed), fault: fault.into(), places: Places::new(HEAP_UNITS * UNIT), mem: Vec::new(), object: HashMap::new(),
            rows: vec![None; ROWS], owner: vec![None; ROWS], shows: vec![None; ROWS], retiring: vec![false; ROWS], read: vec![[0; LINES]; ROWS],
            tex: HashMap::new(), next_tex: 1, cells: [None; CELLS], moved: [0; CELLS], half: None,
            scans: if fault == "one-scan" { 1 } else { 2 }, open: None, last: 0,
            lines: Default::default(), ended: [0; LINES], handed: [0; LINES], views: Vec::new(), prepared: Vec::new(), late: 0, miscount: None, asked: 0 }
    }
    fn is(&self, f: &str) -> bool { self.fault == f }
    fn raw(&self, l: Lease) -> Raw {
        let p = self.places.place(l).expect("a place");
        Raw { heap: self.object[&p.heap], at: p.at / UNIT, units: p.bytes / UNIT }
    }

    // heaps
    fn heap(&mut self, late: bool) {
        let h = self.places.heap_add(late);
        self.mem.push(Some(vec![0; HEAP_UNITS as usize]));
        self.object.insert(h, self.mem.len() - 1);
        self.late += late as u64;
    }
    fn place(&mut self, units: u64) -> Result<Lease, String> {
        let align = if self.rng.to(4) == 0 { 2 * UNIT } else { UNIT };
        let l = match self.places.take(units * UNIT, align, 0, units as u32) {
            Some(l) => l,
            None => { self.heap(true); self.places.take(units * UNIT, align, 0, units as u32).ok_or("full: a new heap has no room")? }
        };
        // The rule itself: nobody can still get to this memory.
        let r = self.raw(l);
        if self.mem[r.heap].is_none() { return Err("freed: a place in a freed heap".into()); }
        let hits = |o: &Raw| o.heap == r.heap && o.at < r.at + r.units && r.at < o.at + o.units;
        if let Some(row) = self.rows.iter().position(|x| x.as_ref().is_some_and(hits)) { return Err(format!("reuse-row: row {row} still leads there")); }
        let open = self.open.iter().flat_map(|o| o.2.iter());
        for op in self.lines.iter().flatten().flat_map(|t| t.ops.iter()).chain(open) {
            if let Op::Fill { to: x, .. } | Op::Patch { to: x, .. } | Op::Direct { from: x, .. } = op {
                if hits(x) { return Err("reuse-work: work under way still has the ID".into()); }
            }
        }
        if self.prepared.iter().any(|p| hits(&p.1)) { return Err("reuse-prepared: a prepared command still has the ID".into()); }
        if self.views.iter().any(|v| hits(&v.1)) { return Err("reuse-view: a view still leads there".into()); }
        if self.tex.values().any(|t| t.lease != STAND_IN && hits(&self.raw(t.lease))) { return Err("overlap: two textures in one place".into()); }
        Ok(l)
    }

    // tickets
    /// The one ticket that is being written.
    fn ticket(&mut self) -> (usize, u64) {
        if self.open.is_none() {
            let line = self.rng.to(PRESENT);
            self.last += 1;
            self.open = Some((line, self.last, Vec::new()));
            if !self.is("open") { self.handed[line] = self.last; }
        }
        let o = self.open.as_ref().expect("open");
        (o.0, o.1)
    }
    fn op(&mut self, op: Op) { self.ticket(); self.open.as_mut().expect("open").2.push(op); }
    fn submit(&mut self) {
        let Some((line, no, ops)) = self.open.take() else { return };
        self.handed[line] = no;
        let wait = if self.is("order") { [0; LINES] } else { self.places.waits(line) };
        self.lines[line].push_back(Ticket { no, wait, ops: ops.into() });
    }
    fn holds(&self, r: Raw, want: &[u32]) -> Result<(), String> {
        let Some(m) = &self.mem[r.heap] else { return Err("freed: work reads a freed heap".into()) };
        let there = &m[r.at as usize..(r.at + r.units) as usize];
        if want.iter().any(|w| there.iter().all(|t| t == w)) { return Ok(()); }
        Err(format!("bytes: wants {want:?}, finds {there:?}"))
    }
    /// One step of one line.
    fn gpu(&mut self, line: usize) -> Result<(), String> {
        let Some(t) = self.lines[line].front() else { return Ok(()) };
        if (0..LINES).any(|l| t.wait[l] > self.ended[l]) { return Ok(()); }
        let Some(op) = self.lines[line].front_mut().and_then(|t| t.ops.pop_front()) else {
            self.ended[line] = self.lines[line].pop_front().expect("a ticket").no;
            return Ok(());
        };
        match op {
            Op::Fill { to, tex, pieces } => {
                let Some(m) = &mut self.mem[to.heap] else { return Err("freed: a fill writes into a freed heap".into()) };
                for p in pieces { m[to.at as usize + p as usize] = tex; }
            }
            Op::Patch { row, to } => self.rows[row] = Some(to),
            Op::Row { row, want } => match self.rows[row] {
                None => return Err(format!("stand-in: row {row} shows nothing, wants {want:?}")),
                Some(r) => self.holds(r, &want)?,
            },
            Op::Direct { from, tex } => self.holds(from, &[tex])?,
        }
        Ok(())
    }
    fn advance(&mut self) {
        let ended = self.ended;
        self.places.advance(&ended);
        while let Some(h) = self.places.heap_return() { let o = self.object.remove(&h).expect("a heap"); self.mem[o] = None; }
    }

    // textures
    /// New storage for a texture: filled and named by the ticket that is being written.
    fn storage(&mut self, t: u32) -> Result<(), String> {
        let units = self.tex[&t].units;
        let new = self.place(units)?;
        let to = self.raw(new);
        let (line, no) = self.ticket();
        let place = self.places.place(new).expect("a place");
        self.fill(&Fill { lease: new, place, version: t as u64, pieces: (0..units as u32).collect() });
        for row in self.tex[&t].rows.clone() {
            if self.retiring[row] { continue; }    // its patch is dropped, it keeps what it has
            let handed = self.handed;
            self.places.row_patch(row as u32, new, line, no, &handed);
            self.op(Op::Patch { row, to });
            self.shows[row] = None;
        }
        let old = std::mem::replace(&mut self.tex.get_mut(&t).expect("tex").lease, new);
        let handed = self.handed;
        if old != STAND_IN { self.places.let_go(old, Holder::Texture, &handed); }
        Ok(())
    }
    fn free_row(&self) -> Option<usize> { (0..ROWS).find(|&r| self.owner[r].is_none()) }
    fn create(&mut self) {
        let Some(row) = self.free_row() else { return };
        let t = self.next_tex;
        self.next_tex += 1;
        let units = 1 + self.rng.to(6) as u64;
        let c = self.rng.to(CELLS);
        self.cells[c] = Some(t);
        self.owner[row] = Some(t);
        self.tex.insert(t, Tex { units, rows: vec![row], ..Tex::default() });
        // Staged: until it is filled the row shows another texture.
        let olds = self.filled_ones();
        if !olds.is_empty() && self.rng.to(2) == 0 {
            let o = olds[self.rng.to(olds.len())];
            let (l, handed) = (self.tex[&o].lease, self.handed);
            if self.places.row_store(row as u32, l, &handed) { self.rows[row] = Some(self.raw(l)); self.shows[row] = Some(o); }
        }
    }
    fn sorted(&self) -> Vec<u32> { let mut v: Vec<u32> = self.tex.keys().copied().collect(); v.sort(); v }
    /// Textures whose bytes are there already.
    fn filled_ones(&self) -> Vec<u32> {
        self.sorted().into_iter().filter(|t| self.tex[t].lease != STAND_IN && self.holds(self.raw(self.tex[t].lease), &[*t]).is_ok()).collect()
    }
    /// Work that samples what the cells name.
    fn draw(&mut self) -> Result<(), String> {
        for _ in 0..1 + self.rng.to(3) {
            let Some(t) = self.cells[self.rng.to(CELLS)] else { continue };
            let live: Vec<usize> = self.tex[&t].rows.iter().copied().filter(|&r| !self.retiring[r]).collect();
            if live.is_empty() { continue; }
            let row = live[self.rng.to(live.len())];
            // A staged texture may be drawn before its upload.
            if let Some(o) = self.shows[row] { if self.rng.to(2) == 0 { self.op(Op::Row { row, want: vec![o, t] }); self.read[row] = self.handed; continue; } }
            // The host brings back what it knows to be named. One that the scans lost shows the stand-in.
            let x = &self.tex[&t];
            if x.lease == STAND_IN && x.misses < self.scans { self.storage(t)?; }
            self.op(Op::Row { row, want: vec![t] });
            self.read[row] = self.handed;
        }
        Ok(())
    }
    /// The game copies a descriptor over another one and forgets the old cell.
    fn move_cell(&mut self) {
        let (a, b) = (self.rng.to(CELLS), self.rng.to(CELLS));
        if a != b && self.cells[a].is_some() && self.moved[a] == 0 { self.cells[b] = self.cells[a].take(); self.moved[b] = 3; }
    }
    /// A scan reads one half of the cells, later the other.
    fn scan(&mut self) {
        let Some(mut seen) = self.half.take() else {
            self.half = Some(self.cells[..CELLS / 2].iter().flatten().copied().collect());
            return;
        };
        seen.extend(self.cells[CELLS / 2..].iter().flatten());
        for m in &mut self.moved { *m = m.saturating_sub(1); }
        let handed = self.handed;
        for t in self.sorted() {
            let x = self.tex.get_mut(&t).expect("tex");
            if seen.contains(&t) { x.misses = 0; continue; }
            // Work handed over between the two scans may use a cell that hid from the first one and was gone at the second.
            if x.misses == 0 || x.misses < self.scans && self.fault != "first-scan" { x.since = handed; }
            x.misses += 1;
        }
    }
    /// Takes storage away where the scans and the GPU allow it.
    fn collect(&mut self) {
        let handed = self.handed;
        for t in self.sorted() {
            let x = &self.tex[&t];
            if x.misses < self.scans || !(self.is("work") || (0..LINES).all(|l| x.since[l] <= self.ended[l])) { continue; }
            let (lease, rows) = (x.lease, x.rows.clone());
            if rows.iter().any(|&r| self.retiring[r]) { self.release_rows(); continue; }
            // Rows of it that show another texture hold that one's lease.
            for &r in &rows {
                if self.shows[r].is_some() && self.places.row_store(r as u32, STAND_IN, &handed) { self.rows[r] = None; self.shows[r] = None; }
            }
            if lease != STAND_IN {
                let own: Vec<u32> = rows.iter().map(|&r| r as u32).collect();
                if !self.places.rows_clear(&own, lease, &handed) { continue; }
                for &r in &rows { self.rows[r] = None; }
                self.places.let_go(lease, Holder::Texture, &handed);
                self.tex.get_mut(&t).expect("tex").lease = STAND_IN;
            }
            if self.tex[&t].misses < self.scans + 2 { continue; }      // it may come back for a while
            if rows.iter().any(|&r| self.rows[r].is_some()) || self.cells.contains(&Some(t)) { continue; }
            for r in rows { self.owner[r] = None; }
            self.tex.remove(&t);
        }
    }
    /// A second row for a texture (another view). The storage must be there: a row the CPU writes leads to filled memory.
    fn add_row(&mut self) {
        let (ids, Some(row)) = (self.filled_ones(), self.free_row()) else { return };
        if ids.is_empty() { return; }
        let t = ids[self.rng.to(ids.len())];
        if self.tex[&t].misses > 0 { return; }
        let (lease, handed) = (self.tex[&t].lease, self.handed);
        if !self.places.row_store(row as u32, lease, &handed) { return; }
        self.rows[row] = Some(self.raw(lease));
        self.owner[row] = Some(t);
        self.tex.get_mut(&t).expect("tex").rows.push(row);
    }
    /// The game releases one row; it is cleared when all work that could read it has ended.
    fn retire_row(&mut self) {
        let row = self.rng.to(ROWS);
        let Some(t) = self.owner[row] else { return };
        if !self.retiring[row] && self.tex[&t].rows.len() > 1 { self.retiring[row] = true; }
    }
    fn release_rows(&mut self) {
        for row in 0..ROWS {
            let (true, Some(t)) = (self.retiring[row], self.owner[row]) else { continue };
            if (0..LINES).any(|l| self.read[row][l] > self.ended[l]) { continue; }
            let handed = self.handed;
            if !self.places.row_store(row as u32, STAND_IN, &handed) { continue; }
            (self.rows[row], self.owner[row], self.retiring[row], self.shows[row]) = (None, None, false, None);
            self.tex.get_mut(&t).expect("tex").rows.retain(|&r| r != row);
        }
    }
    /// Somebody takes a view, or prepares a command with the raw ID in it.
    fn view(&mut self) {
        let ids = self.filled_ones();
        if ids.is_empty() { return; }
        let t = ids[self.rng.to(ids.len())];
        let (l, raw) = (self.tex[&t].lease, self.raw(self.tex[&t].lease));
        if self.rng.to(2) == 0 {
            if !self.is("prepared") { self.places.hold(l, Holder::Prepared); }
            self.prepared.push((l, raw, t));
        } else {
            let who = if self.rng.to(2) == 0 { Holder::View } else { Holder::Cache };
            self.places.hold(l, who);
            self.views.push((l, raw, t, who));
        }
    }
    fn unview(&mut self) {
        if !self.views.is_empty() && self.rng.to(2) == 0 {
            let i = self.rng.to(self.views.len());
            let (l, from, tex, who) = self.views.swap_remove(i);
            // Used once more, by a queue or by the present, and dropped at once.
            if self.rng.to(2) == 0 {
                self.submit();
                self.last += 1;
                self.handed[PRESENT] = self.last;
                self.lines[PRESENT].push_back(Ticket { no: self.last, wait: [0; LINES], ops: VecDeque::from([Op::Direct { from, tex }]) });
            } else { self.op(Op::Direct { from, tex }); }
            let handed = self.handed;
            self.places.let_go(l, who, &handed);
        } else if !self.prepared.is_empty() {
            let i = self.rng.to(self.prepared.len());
            let (l, from, tex) = self.prepared.swap_remove(i);
            self.op(Op::Direct { from, tex });
            let handed = self.handed;
            if !self.is("prepared") { self.places.let_go(l, Holder::Prepared, &handed); }
        }
    }
    /// The storage of a named texture is replaced, on whatever line is being written.
    fn replace(&mut self) -> Result<(), String> {
        let ids: Vec<u32> = self.sorted().into_iter().filter(|t| self.tex[t].lease != STAND_IN && self.tex[t].misses == 0).collect();
        if ids.is_empty() { return Ok(()); }
        let t = ids[self.rng.to(ids.len())];
        self.storage(t)
    }

    /// The counters against a plain count.
    fn counters(&self) -> Result<(), String> {
        let s = self.places.stats();
        let heaps = self.places.heaps();
        let used: u64 = heaps.iter().map(|h| h.1).sum();
        let holes: u64 = heaps.iter().flat_map(|h| self.places.holes(h.0)).map(|h| h.1).sum();
        let live = self.mem.iter().flatten().count() as u64;
        if s.heaps != live || s.place_bytes != used || s.free_bytes != holes || s.heap_bytes != used + holes || s.made_late != self.late || s.made != s.heaps + s.returned || s.returned_bytes != s.returned * HEAP_UNITS * UNIT {
            return Err(format!("count: {s:?} but {live} heaps, {used} used, {holes} free, {} late", self.late));
        }
        // Who alone holds a place: bit 0 the texture or a prepared command, 1 a row, 2 a view, 3 the cache.
        let mut by: HashMap<Lease, u32> = HashMap::new();
        let one = self.tex.values().map(|t| (t.lease, 1)).chain(self.prepared.iter().map(|p| (p.0, 1)))
            .chain((0..ROWS).map(|r| (self.places.row(r as u32), 2)))
            .chain(self.views.iter().map(|v| (v.0, if v.3 == Holder::View { 4 } else { 8 })));
        for (l, bit) in one { if l != STAND_IN { *by.entry(l).or_default() |= bit; } }
        let only = |bit: u32| by.values().filter(|&&b| b == bit).count() as u64;
        if (s.row_only, s.view_only, s.cache_only, s.waiting) != (only(2), only(4), only(8), s.places - by.len() as u64) {
            return Err(format!("count: {s:?} but alone: rows {}, views {}, cache {}", only(2), only(4), only(8)));
        }
        for h in heaps { if self.places.holes(h.0).windows(2).any(|w| w[0].0 + w[0].1 >= w[1].0) { return Err("count: holes that touch".into()); } }
        Ok(())
    }

    fn run(mut self, steps: usize) -> Result<core::Stats, String> {
        // Every run does one thing more often than the others.
        let often = self.rng.to(26);
        for _ in 0..steps {
            let what = if self.rng.to(5) == 0 { often } else { self.rng.to(26) };
            match what {
                0 | 1 => self.create(),
                2..=5 => self.draw()?,
                6 | 7 => self.submit(),
                8 => self.replace()?,
                9 => self.view(),
                10 | 11 => self.unview(),
                12 => self.move_cell(),
                13 => { let c = self.rng.to(CELLS); self.cells[c] = None; }
                14 | 15 => self.scan(),
                16 => self.collect(),
                17 => self.add_row(),
                18 => { self.retire_row(); self.release_rows(); }
                19 => if self.places.heap_wanted() { self.heap(false) },
                20 => {
                    self.advance();
                    // Heaps chosen to become empty. What `replace` makes anew then goes elsewhere, by the same rules as always.
                    self.asked += 1;
                    for m in self.places.movable(self.asked, 4, 8 * UNIT) {
                        let r = self.raw(m.lease);
                        if r.units != m.tag as u64 || m.bytes != r.units * UNIT || !self.tex.values().any(|t| t.lease == m.lease) { return Err("move: not a texture that is there".into()); }
                    }
                    // Kept for the end: a wrong read says more than a wrong count.
                    if let (None, Err(e)) = (&self.miscount, self.counters()) { self.miscount = Some(e); }
                }
                _ => { let l = self.rng.to(LINES); for _ in 0..1 + self.rng.to(4) { self.gpu(l)?; } }
            }
        }
        // The end: nothing named, all work done. Everything must come back.
        self.cells = [None; CELLS];
        while !self.views.is_empty() || !self.prepared.is_empty() { self.unview(); }
        for _ in 0..40 {
            self.submit();
            for _ in 0..4000 { if self.lines.iter().all(|l| l.is_empty()) { break; } for l in 0..LINES { self.gpu(l)?; } }
            if self.lines.iter().any(|l| !l.is_empty()) { return Err("stuck: tickets wait for each other".into()); }
            self.advance();
            self.release_rows();
            self.scan();
            self.collect();
        }
        if let Some(e) = self.miscount.take() { return Err(e); }
        self.counters()?;
        let s = self.places.stats();
        if s.places != 0 || s.heaps > 1 || !self.tex.is_empty() {
            return Err(format!("left: {} places, {} heaps, {} textures", s.places, s.heaps, self.tex.len()));
        }
        Ok(s)
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let arg = |n: &str| args.iter().position(|a| a == n).map(|i| args[i + 1].clone());
    let from: u64 = arg("--from").map_or(1, |v| v.parse().expect("a number"));
    let n: u64 = arg("--seeds").map_or(20_000, |v| v.parse().expect("a number"));
    let fault = arg("--fault").unwrap_or_default();
    assert!(["", "open", "order", "one-scan", "first-scan", "work", "prepared"].contains(&fault.as_str()), "no such fault");
    std::panic::set_hook(Box::new(|_| {}));
    let mut kinds: HashMap<String, (u64, u64, String)> = HashMap::new();
    let mut sum = [0u64; 6];
    for seed in REGRESSION.iter().copied().chain(from..from + n) {
        let steps = 60 + (seed % 7) as usize * 90;
        let r = std::panic::catch_unwind(|| World::new(seed, &fault).run(steps)).unwrap_or_else(|p| {
            let m = p.downcast_ref::<String>().cloned().or_else(|| p.downcast_ref::<&str>().map(|s| s.to_string()));
            Err(format!("panic: {}", m.unwrap_or_default()))
        });
        match r {
            Ok(s) => for (a, b) in sum.iter_mut().zip([s.made, s.made_late, s.returned, s.refused, s.patch_waits, 1]) { *a += b; },
            Err(e) => {
                let k = e.split(':').next().unwrap_or("").to_string();
                let at = kinds.entry(k).or_insert((0, seed, e));
                at.0 += 1;
            }
        }
    }
    println!("{} runs clean; heaps made {}, of these late {}, returned {}; refused {}; tickets that wait for a patch {}", sum[5], sum[0], sum[1], sum[2], sum[3], sum[4]);
    let mut kinds: Vec<_> = kinds.into_iter().collect();
    kinds.sort();
    for (k, (n, seed, e)) in &kinds { println!("FAIL {k} {n} times, first seed {seed}: {}", e.chars().take(200).collect::<String>()); }
    std::process::exit(!kinds.is_empty() as i32);
}
