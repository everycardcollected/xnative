//! The slow way of src/core_rs/places/core.rs, to compare with in search.rs: `take` sorts all heaps and walks every hole. places core: where a small
//! read-only texture lies in the shared heaps, and when its place may be used again. No Metal,
//! no lock, no clock: the caller holds one lock over every call. A LEASE stands for one Metal texture in one place. It is held by everything that can
//! still lead somebody to that memory. P1 A place is used again only when nothing holds its lease and all GPU work handed over until the last holder
//! let go has ended, on every line. P2 A row of the VIEWS table holds the lease of the texture whose ID is in it. It lets go when the ticket that
//! patches it is written: that ticket is handed over then, so by P1 the place waits for it and for all work before it. P3 The GPU patches a row in
//! the ticket that fills the texture, behind the fill, on the line of that ticket. Tickets are written one after another and share one row of
//! numbers. Every ticket waits on the GPU for the last earlier ticket of each other line that patched a row (`waits`). So the later patch wins, no
//! ticket reads a row or a texture before it is there, and a wait always points back. P4 Storage is taken away without a patch: the CPU writes the
//! stand-in into the rows. It may, because the texture is taken away only when all work that could read these rows has ended. With a patch under way
//! it is refused, or the patch would put the old ID back. WHAT is to be filled is said here (`Fill`), HOW it is filled is behind `Filler`: no rule
//! depends on it. P5 A heap that is LEAVING gets no new texture, so it becomes empty. Its textures are made anew elsewhere by the caller, who copies
//! on the GPU and lets go of the old place like of any other: P1 is the only thing that frees a place. What is in doubt stays. No timer and no memory
//! limit; a number of frames only says when a texture is asked for again.

use std::collections::{BTreeMap, HashMap};

/// So many heaps are emptied at a time.
const LEAVING: usize = 4;
/// What stays may fill the heaps that stay up to this, in percent. Emptying more would only make new heaps.
const FULL: u64 = 85;
/// Frames until a texture that did not move is asked for again, and until a heap that did not get empty is left alone for as long.
const AGAIN: u64 = 60;
const STUCK: u64 = 600;

/// The hardware queues and, last, the async present.
pub const LINES: usize = 4;
/// The last ticket of each line, 0 for none. Numbers grow over all lines together. "Handed over" includes the ticket that is being encoded.
pub type At = [u64; LINES];
/// What Metal asks for (heapTextureSizeAndAlign gave 128 for every kind tried).
pub const UNIT: u64 = 128;

/// 0 is the stand-in: no texture of ours.
pub type Lease = u64;
pub const STAND_IN: Lease = 0;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Holder {
    /// The Metal texture itself.
    Texture,
    /// A view of it, or a buffer over the same memory.
    View,
    /// A view in a cache that nobody empties by itself (nonbcWrCache).
    Cache,
    /// A fill or a patch that is prepared and not in a ticket yet.
    Prepared,
    /// Nobody can say when it ends: never let go.
    Kept,
    /// Rows; only this file counts them.
    Row,
}
const HOLDERS: usize = 6;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Place { pub heap: u32, pub at: u64, pub bytes: u64 }

/// Pieces of a texture whose storage does not hold what the guest's memory held at `version`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Fill { pub lease: Lease, pub place: Place, pub version: u64, pub pieces: Vec<u32> }
/// Writes the commands of a fill into the ticket that is being written. Everything the ticket has behind them sees the
/// pieces filled. Whatever it makes over the place to get there holds the lease like any view.
pub trait Filler { fn fill(&mut self, job: &Fill); }

/// A texture to be made anew elsewhere.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Move { pub lease: Lease, pub bytes: u64, pub tag: u32 }

struct Held { place: Place, by: [u32; HOLDERS], free_after: At, tag: u32, asked: u64 }
impl Held { fn free(&self) -> bool { self.by.iter().all(|&n| n == 0) } }

/// `leases`: by offset. `leaving`: since that frame. `alone`: not to be emptied before that one.
struct Heap { group: u32, used: u64, holes: BTreeMap<u64, u64>, leases: BTreeMap<u64, Lease>, leaving: Option<u64>, alone: u64 }

/// What the row shows, and the last ticket that patches it.
struct Row { lease: Lease, line: usize, ticket: u64 }

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct Stats {
    pub heaps: u64, pub empty_heaps: u64, pub heap_bytes: u64,
    /// In heaps, in no place; that of the empty heaps is a part of it.
    pub free_bytes: u64, pub empty_bytes: u64,
    pub places: u64, pub place_bytes: u64,
    /// Nothing holds them, the GPU is not done.
    pub waiting: u64, pub waiting_bytes: u64,
    /// Held by rows alone; by views alone; by the cache of write views alone; for good.
    pub row_only: u64, pub row_only_bytes: u64, pub view_only: u64, pub view_only_bytes: u64,
    pub cache_only: u64, pub cache_only_bytes: u64, pub kept: u64, pub kept_bytes: u64,
    /// Heaps made; of these by the executor's thread, because the worker was late; given back to macOS.
    pub made: u64, pub made_late: u64, pub returned: u64, pub returned_bytes: u64,
    /// Storage that could not be taken away because a row was being patched.
    pub refused: u64,
    /// Tickets that wait for a patch of another line.
    pub patch_waits: u64,
    pub most_heap_bytes: u64,
    /// Heaps chosen to be emptied; of these, given up because something in them did not move; emptied.
    pub leaving: u64, pub stuck: u64, pub emptied: u64,
    /// Heaps in use that are under a quarter, half, three quarters full, and fuller.
    pub fill: [u64; 4],
    /// Heaps in use by the size that most of their bytes are in: textures up to 16 KiB, 64 KiB, 256 KiB, larger.
    pub sizes: [u64; 4],
}

pub struct Places {
    heap_bytes: u64,
    heaps: Vec<Option<Heap>>,
    held: HashMap<Lease, Held>,
    next: Lease,
    waiting: Vec<Lease>,
    rows: HashMap<u32, Row>,
    /// The last ticket of each line that patches a row.
    patched: At,
    /// From the last `advance`. Older than the truth is safe.
    ended: At,
    making: bool,
    count: Stats,
}

fn passed(ticket: &At, ended: &At) -> bool { (0..LINES).all(|l| ticket[l] <= ended[l]) }

impl Places {
    pub fn new(heap_bytes: u64) -> Places {
        assert!(heap_bytes > 0 && heap_bytes % UNIT == 0);
        Places { heap_bytes, heaps: Vec::new(), held: HashMap::new(), next: 1, waiting: Vec::new(), rows: HashMap::new(),
                 patched: [0; LINES], ended: [0; LINES], making: false, count: Stats::default() }
    }

    // heaps

    /// 1 for the worker: make a heap, list it, ask for residency, then call `heap_add`. Said once for each heap.
    pub fn heap_wanted(&mut self) -> bool {
        let want = !self.making && !self.heaps.iter().flatten().any(|h| h.used == 0);
        self.making |= want;
        want
    }
    /// The worker could not make it: ask again.
    pub fn heap_failed(&mut self) { self.making = false; }
    /// A heap that is listed and requested. `late`: the executor's thread made it, because `take` found no room.
    pub fn heap_add(&mut self, late: bool) -> u32 {
        if late { self.count.made_late += 1; } else { self.making = false; }
        self.count.made += 1;
        let heap = Heap { group: 0, used: 0, holes: BTreeMap::from([(0, self.heap_bytes)]), leases: BTreeMap::new(), leaving: None, alone: 0 };
        let i = self.heaps.iter().position(|h| h.is_none()).unwrap_or_else(|| { self.heaps.push(None); self.heaps.len() - 1 });
        self.heaps[i] = Some(heap);
        let all = self.heaps.iter().flatten().count() as u64 * self.heap_bytes;
        self.count.most_heap_bytes = self.count.most_heap_bytes.max(all);
        i as u32
    }
    /// An empty heap to take off the list and release, now. Only the spare stays: a listed heap costs its full size, and the
    /// driver keeps released ones for a while by itself. P1 holds for every place that was in it, so no GPU work can reach it.
    pub fn heap_return(&mut self) -> Option<u32> {
        if self.heaps.iter().flatten().filter(|h| h.used == 0).count() <= 1 { return None; }
        let i = self.heaps.iter().rposition(|h| h.as_ref().is_some_and(|h| h.used == 0))?;
        self.heaps[i] = None;
        self.count.returned += 1;
        self.count.returned_bytes += self.heap_bytes;
        Some(i as u32)
    }

    // places

    /// A place, held by the texture that is made in it. None: no heap has room; make one, `heap_add(true)`, ask again.
    /// The fullest heap that has room is taken, so that the others can become empty. A heap serves one `group` until it is
    /// empty again. A heap that is leaving is the last choice before a new one, and stays then. `tag`: whose it is, see `movable`.
    pub fn take(&mut self, bytes: u64, align: u64, group: u32, tag: u32) -> Option<Lease> {
        assert!(bytes > 0 && align > 0);
        let bytes = bytes.div_ceil(UNIT) * UNIT;
        let align = align.max(UNIT);
        assert!(bytes <= self.heap_bytes && align % UNIT == 0);
        let mut order: Vec<usize> = (0..self.heaps.len())
            .filter(|&i| self.heaps[i].as_ref().is_some_and(|h| (h.used == 0 || h.group == group) && self.heap_bytes - h.used >= bytes)).collect();
        order.sort_by_key(|&i| self.heaps[i].as_ref().map_or((false, std::cmp::Reverse(0)), |h| (h.leaving.is_some(), std::cmp::Reverse(h.used))));
        for i in order {
            let h = self.heaps[i].as_mut()?;
            let fits = |(&at, &len): (&u64, &u64)| { let a = at.div_ceil(align) * align; (a + bytes <= at + len).then_some((len, at, a)) };
            let Some((len, hole, at)) = h.holes.iter().filter_map(fits).min() else { continue };
            h.holes.remove(&hole);
            if at > hole { h.holes.insert(hole, at - hole); }
            if at + bytes < hole + len { h.holes.insert(at + bytes, hole + len - at - bytes); }
            h.group = group;
            h.used += bytes;
            h.leaving = None;
            let id = self.next;
            h.leases.insert(at, id);
            self.next += 1;
            let mut by = [0; HOLDERS];
            by[Holder::Texture as usize] = 1;
            self.held.insert(id, Held { place: Place { heap: i as u32, at, bytes }, by, free_after: [0; LINES], tag, asked: 0 });
            return Some(id);
        }
        None
    }
    pub fn place(&self, lease: Lease) -> Option<Place> { self.held.get(&lease).map(|h| h.place) }

    fn add(&mut self, lease: Lease, who: Holder) {
        if lease == STAND_IN { return; }
        let h = self.held.get_mut(&lease).expect("a lease that ended");
        assert!(!h.free(), "a lease nobody held any more");
        h.by[who as usize] += 1;
    }
    /// Another holder. Only while somebody holds it already.
    pub fn hold(&mut self, lease: Lease, who: Holder) { assert!(who != Holder::Row); self.add(lease, who); }
    fn drop_one(&mut self, lease: Lease, who: Holder, handed: &At) {
        if lease == STAND_IN { return; }
        let h = self.held.get_mut(&lease).expect("a lease that ended");
        assert!(h.by[who as usize] > 0, "let go twice");
        h.by[who as usize] -= 1;
        if h.free() { h.free_after = *handed; self.waiting.push(lease); }
    }
    /// `handed`: the last ticket of each line that exists now.
    pub fn let_go(&mut self, lease: Lease, who: Holder, handed: &At) {
        assert!(who != Holder::Row && who != Holder::Kept);
        self.drop_one(lease, who, handed);
    }

    // rows

    fn patching(&self, row: u32) -> bool { self.rows.get(&row).is_some_and(|r| r.ticket > self.ended[r.line]) }
    fn show(&mut self, row: u32, lease: Lease, line: usize, ticket: u64, handed: &At) {
        self.add(lease, Holder::Row);
        let old = if lease == STAND_IN { self.rows.remove(&row) } else { self.rows.insert(row, Row { lease, line, ticket }) };
        if let Some(old) = old { self.drop_one(old.lease, Holder::Row, handed); }
    }
    /// The CPU writes a row that no work under way depends on: a new one, one that is staged with the ID of another texture,
    /// one that is cleared. False: a patch is under way, nothing changed, ask again later.
    pub fn row_store(&mut self, row: u32, lease: Lease, handed: &At) -> bool {
        if self.patching(row) { return false; }
        self.show(row, lease, 0, 0, handed);
        true
    }
    /// `ticket` of `line` patches the row, behind the fill of the texture. `handed` has this ticket in it.
    pub fn row_patch(&mut self, row: u32, lease: Lease, line: usize, ticket: u64, handed: &At) {
        assert!(lease != STAND_IN && self.patched.iter().all(|&t| t <= ticket), "tickets are written one after another");
        assert!(handed[line] >= ticket, "the ticket that is being written counts as handed over");
        self.patched[line] = ticket;
        self.show(row, lease, line, ticket, handed);
    }
    /// What the ticket of `line` that is being written must wait for on the GPU before it starts: ask when it is handed over.
    pub fn waits(&mut self, line: usize) -> At {
        let mut w = [0; LINES];
        for l in 0..LINES { if l != line && self.patched[l] > self.ended[l] { w[l] = self.patched[l]; } }
        self.count.patch_waits += (w != [0; LINES]) as u64;
        w
    }
    /// The storage of a texture is taken away: nothing names it, and all work that could use it has ended. The caller writes
    /// the stand-in into `rows`, then lets go of the texture and its views. False: a row is being patched, nothing changed.
    pub fn rows_clear(&mut self, rows: &[u32], lease: Lease, handed: &At) -> bool {
        if rows.iter().any(|&r| self.patching(r) || ![lease, STAND_IN].contains(&self.row(r))) { self.count.refused += 1; return false; }
        for &r in rows { self.row_store(r, STAND_IN, handed); }
        true
    }
    /// The texture whose ID is in the row once all tickets handed over have ended.
    pub fn row(&self, row: u32) -> Lease { self.rows.get(&row).map_or(STAND_IN, |r| r.lease) }

    // time passes

    /// `ended`: the last ticket of each line up to which all have ended. Gives places back. Never waits.
    pub fn advance(&mut self, ended: &At) {
        self.ended = *ended;
        for lease in std::mem::take(&mut self.waiting) {
            if !passed(&self.held[&lease].free_after, ended) { self.waiting.push(lease); continue; }
            let Place { heap, mut at, mut bytes } = self.held.remove(&lease).expect("waiting").place;
            let h = self.heaps[heap as usize].as_mut().expect("a heap with a place in it");
            h.used -= bytes;
            h.leases.remove(&at);
            if h.used == 0 { self.count.emptied += h.leaving.take().is_some() as u64; }
            if let Some((&a, &n)) = h.holes.range(..at).next_back() && a + n == at { h.holes.remove(&a); at = a; bytes += n; }
            if let Some(n) = h.holes.remove(&(at + bytes)) { bytes += n; }
            h.holes.insert(at, bytes);
        }
    }

    // emptying heaps

    /// Textures to be made anew somewhere else, at most `max` and about `bytes` in all. They lie in the emptiest heaps, which get
    /// nothing new from now on. The caller sees by the lease whether the texture has moved since. Nothing while the heaps that would stay had too little room. `now`: a frame number, from 1 on, that never falls.
    pub fn movable(&mut self, now: u64, max: usize, bytes: u64) -> Vec<Move> {
        let (mut out, mut left) = (Vec::new(), bytes);
        for h in self.heaps.iter_mut().flatten() {
            if h.used > 0 && h.leaving.is_some_and(|since| since + STUCK <= now) { h.leaving = None; h.alone = now + STUCK; self.count.stuck += 1; }
        }
        let used: u64 = self.heaps.iter().flatten().map(|h| h.used).sum();
        let mut leaving = self.heaps.iter().flatten().filter(|h| h.used > 0 && h.leaving.is_some()).count();
        let mut stay = self.heaps.iter().flatten().filter(|h| h.used > 0 && h.leaving.is_none()).count() as u64;
        while leaving < LEAVING && stay > 1 && used * 100 <= (stay - 1) * self.heap_bytes * FULL {
            let emptiest = self.heaps.iter_mut().flatten().filter(|h| h.used > 0 && h.leaving.is_none() && h.alone <= now).min_by_key(|h| h.used);
            let Some(h) = emptiest else { break };
            h.leaving = Some(now);
            self.count.leaving += 1;
            leaving += 1;
            stay -= 1;
        }
        for h in self.heaps.iter().flatten().filter(|h| h.leaving.is_some()) {
            for l in h.leases.values() {
                if out.len() == max || left == 0 { return out; }
                let Some(x) = self.held.get_mut(l) else { continue };
                if x.by[Holder::Texture as usize] == 0 || x.asked != 0 && now < x.asked + AGAIN { continue; }
                x.asked = now;
                left = left.saturating_sub(x.place.bytes);
                out.push(Move { lease: *l, bytes: x.place.bytes, tag: x.tag });
            }
        }
        out
    }

    // reading the state

    /// Looks at every place: for reports, not for every frame.
    pub fn stats(&self) -> Stats {
        let mut s = self.count;
        for h in self.heaps.iter().flatten() {
            s.heaps += 1;
            s.heap_bytes += self.heap_bytes;
            s.free_bytes += self.heap_bytes - h.used;
            if h.used == 0 { s.empty_heaps += 1; s.empty_bytes += self.heap_bytes; } else { s.fill[(h.used * 4 / self.heap_bytes).min(3) as usize] += 1; }
        }
        let mut by_size = vec![[0u64; 4]; self.heaps.len()];
        for h in self.held.values() {
            let b = h.place.bytes;
            by_size[h.place.heap as usize][[16 << 10, 64 << 10, 256 << 10].iter().filter(|&&n| b > n).count()] += b;
            let add = |n: &mut u64, m: &mut u64| { *n += 1; *m += b; };
            add(&mut s.places, &mut s.place_bytes);
            let only = |who: Holder| h.by.iter().enumerate().all(|(i, &n)| (n > 0) == (i == who as usize));
            if h.by[Holder::Kept as usize] > 0 { add(&mut s.kept, &mut s.kept_bytes); }
            if h.free() { add(&mut s.waiting, &mut s.waiting_bytes); }
            else if only(Holder::Row) { add(&mut s.row_only, &mut s.row_only_bytes); }
            else if only(Holder::View) { add(&mut s.view_only, &mut s.view_only_bytes); }
            else if only(Holder::Cache) { add(&mut s.cache_only, &mut s.cache_only_bytes); }
        }
        for b in by_size { if let Some((i, _)) = b.iter().enumerate().filter(|x| *x.1 > 0).max_by_key(|x| *x.1) { s.sizes[i] += 1; } }
        s
    }
    /// Bytes used in each heap.
    pub fn heaps(&self) -> Vec<(u32, u64)> {
        self.heaps.iter().enumerate().filter_map(|(i, h)| h.as_ref().map(|h| (i as u32, h.used))).collect()
    }
    /// The free pieces of a heap: (offset, bytes), in order.
    pub fn holes(&self, heap: u32) -> Vec<(u64, u64)> {
        self.heaps[heap as usize].as_ref().map_or(Vec::new(), |h| h.holes.iter().map(|(&a, &n)| (a, n)).collect())
    }
}
