//! The counts of the [TM_LEVELS] line (src/core_rs/texmem/levels.rs).
//! levels --test-threads=1 --nocapture also prints the times with 85,000 records
#![allow(dead_code)]
#[path = "../../src/core_rs/texmem/core.rs"] mod core;
#[path = "../../src/core_rs/texmem/lock.rs"] #[allow(dead_code)] mod lock;
#[path = "../../src/core_rs/texmem/shared.rs"] mod shared;
use core::levels::{Frame, Sums};
use core::*;
use std::time::Instant;

type Tm = TexMem<u32>;
const G: u64 = GRANULE;
const VA: u64 = 1 << 32;
/// Four levels: 4 granules, 1, and two small ones that share the last granule.
const MIPS: [(u64, u64, u32); 4] = [(0, 4 * G, 0), (4 * G, G, 1), (5 * G, PART, 2), (5 * G + PART, 4096, 3)];
const SLAB: u64 = 6 * G;
const SIZE: [u64; 4] = [4 * G, G, PART, 4096];
fn arr<T: Copy + Default>(v: &[T]) -> [T; 16] { let mut a = [T::default(); 16]; a[..v.len()].copy_from_slice(v); a }
fn make(t: &mut Tm, va: u64, slices: u64, page_at: impl Fn(u64) -> u32) -> u32 {
    let all: Vec<_> = (0..slices).flat_map(|s| MIPS.iter().map(move |m| (s * SLAB + m.0, m.1, m.2, s as u32))).collect();
    let id = t.add(Shape::new(va, slices * SLAB, all.iter().map(|m| (m.0, m.1, m.2))), 0, (va >> 16) as u32, page_at);
    t.watch_levels(id, all, arr(&SIZE.map(|b| b * slices)), arr(&SIZE.map(|b| (b.div_ceil(PART) * slices) as u32)));
    id
}
fn frame(t: &mut Tm) -> (Sums, Frame) { let l = t.changed_levels(); t.look_at(&l); t.level_counts() }
fn scan(t: &mut Tm, saw: &[(u32, u16)]) { t.scan_begin(); for (i, m) in saw { t.scan_saw(*i, *m); } t.scan_end(true, 0); }
const WHOLE: i64 = (5 * G + PART + 4096) as i64;
const TAIL: i64 = (PART + 4096) as i64;

#[test]
fn known_numbers() {
    let mut t = Tm::new();
    t.count_levels();
    // Pages behind the two smallest levels only; the first view names everything.
    let id = make(&mut t, VA, 1, |va| if va == VA + 5 * G { 5 } else { NO_PAGE });
    assert_eq!(frame(&mut t).0, Sums::default(), "nothing names it");
    t.name(id, 15);
    let (s, f) = frame(&mut t);
    assert_eq!(s, Sums { textures: 1, whole: WHOLE, named: WHOLE, paged: TAIL, above: 1, ..Sums::default() });
    assert_eq!(f, Frame { begun: 1, begun_bytes: TAIL as u64, looked: 1, ..Frame::default() });
    // Level 1 comes: finer by one, and the two small ones are kept, one piece each.
    t.map(VA + 4 * G, &[4], 0);
    let (s, f) = frame(&mut t);
    assert_eq!((s.paged, s.above, s.partly), (TAIL + G as i64, 1, 0));
    assert_eq!(f, Frame { finer: 1, kept_bytes: TAIL as u64, kept_pieces: 2, came_bytes: G, looked: 1, ..Frame::default() });
    // Two of the four pages of level 0.
    t.map(VA, &[0, 1], 0);
    let (s, f) = frame(&mut t);
    assert_eq!((s.paged, s.above, s.partly), (WHOLE, 0, 1));
    assert_eq!((f.finer, f.kept_bytes, f.kept_pieces), (1, TAIL as u64 + G, 6));
    // It goes and comes back within one frame, and one page changes for another: no change of level.
    t.map(VA, &[NO_PAGE, NO_PAGE], 0);
    t.map(VA, &[0, 7], 0);
    assert_eq!(frame(&mut t), (s, Frame { looked: 1, ..Frame::default() }));
    assert_eq!(frame(&mut t), (s, Frame::default()), "a frame without a change looks at nothing");
    // The next scan finds only a view from level 2 on.
    t.scan_begin(); t.scan_end(true, 0);   // `name` was in the first scan's time
    frame(&mut t);
    scan(&mut t, &[(id, 12)]);
    let (s, f) = frame(&mut t);
    assert_eq!((s.textures, s.named, s.paged, s.above, s.partly), (1, TAIL, TAIL, 0, 0));
    assert_eq!((f.coarser + f.begun, f.finer, f.came_bytes), (1, 0, 0));
    // No page is left behind what it names.
    t.map(VA + 5 * G, &[NO_PAGE], 0);
    let (s, f) = frame(&mut t);
    assert_eq!(s, Sums { textures: 1, whole: WHOLE, named: TAIL, empty_textures: 1, empty: TAIL, ..Sums::default() });
    assert_eq!((f.ended, f.coarser), (1, 0));
    t.remove(id);
    assert_eq!(frame(&mut t).0, Sums::default(), "removed");
}
#[test]
fn a_view_that_ends_makes_it_coarser() {
    let mut t = Tm::new();
    t.count_levels();
    let id = make(&mut t, VA, 1, |va| ((va - VA) / G) as u32);
    scan(&mut t, &[(id, 15)]);
    frame(&mut t);
    scan(&mut t, &[(id, 14)]);
    let f = frame(&mut t).1;
    assert_eq!(f, Frame { coarser: 1, kept_bytes: G + TAIL as u64, kept_pieces: 6, looked: 1, ..Frame::default() });
}
#[test]
fn an_array_whose_slices_differ() {
    let mut t = Tm::new();
    t.count_levels();
    // Slice 0 has all pages, slice 1 only its last one, slice 2 none.
    let id = make(&mut t, VA, 3, |va| { let g = (va - VA) / G; if g < 6 || g == 11 { g as u32 } else { NO_PAGE } });
    t.name(id, 15);
    let s = frame(&mut t).0;
    assert_eq!((s.mixed, s.mixed_bytes, s.paged, s.partly), (1, 2 * WHOLE - TAIL, 3 * WHOLE, 0));
    t.map(VA + 6 * G, &(6..18).collect::<Vec<_>>(), 0);
    let s = frame(&mut t).0;
    assert_eq!((s.mixed, s.mixed_bytes, s.paged), (0, 0, 3 * WHOLE));
}
#[test]
fn off_counts_nothing() {
    let mut t = Tm::new();
    let id = make(&mut t, VA, 1, |_| 5);
    t.name(id, 15);
    assert_eq!(frame(&mut t), (Sums::default(), Frame::default()));
}

struct Rnd(u64);
impl Rnd { fn below(&mut self, n: u64) -> u64 { self.0 ^= self.0 << 13; self.0 ^= self.0 >> 7; self.0 ^= self.0 << 17; (self.0 >> 11) % n } }
/// What a texture is named for and where its pages are, counted afresh from a plain model, against the sums that moved.
#[test]
fn random_against_a_plain_count() {
    struct M { id: u32, va: u64, slices: u64, want: u16, named: u16, seen: u16, live: bool }
    for seed in 1..=300u64 {
        let mut r = Rnd(seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
        let mut t = Tm::new();
        t.count_levels();
        let mut pages: Vec<u32> = (0..12 * 12).map(|g| if g % 3 == 0 { NO_PAGE } else { g }).collect();
        let mut all: Vec<M> = Vec::new();
        let mut firsts: Vec<(u32, u32)> = Vec::new();   // of the frame before: id, first level
        for step in 0..400 {
            match r.below(10) {
                0 if all.len() < 12 => {
                    let at = (0..12).find(|i| all.iter().all(|m| m.va != VA + i * 2 * SLAB)).unwrap();
                    let (va, slices) = (VA + at * 2 * SLAB, 1 + r.below(2));
                    let id = make(&mut t, va, slices, |a| pages[((a - VA) / G) as usize]);
                    all.push(M { id, va, slices, want: 0, named: 0, seen: 0, live: false });
                }
                1 if !all.is_empty() && r.below(4) == 0 => { let i = r.below(all.len() as u64) as usize; t.remove(all.swap_remove(i).id); }
                2..=4 if !all.is_empty() => {
                    let i = r.below(all.len() as u64) as usize;
                    let (m, bits) = (&mut all[i], 15u16 << r.below(4) & 15);
                    t.name(m.id, bits);
                    m.want = if m.live { m.want | bits } else { bits };
                    m.named |= bits; m.live = true;
                }
                5..=7 => {
                    let (g, n) = (r.below(140) as usize, 1 + r.below(4) as usize);
                    let to: Vec<u32> = (0..n).map(|k| if r.below(2) == 0 { NO_PAGE } else { (g + k) as u32 + 200 * r.below(3) as u32 }).collect();
                    t.map(VA + g as u64 * G, &to, 0);
                    pages[g..g + n].copy_from_slice(&to);
                }
                8 => {
                    t.scan_begin();
                    for m in &mut all { m.named = 0; m.seen = if r.below(3) == 0 { 0 } else { 15 << r.below(4) & 15 }; if m.seen != 0 { t.scan_saw(m.id, m.seen); } }
                    t.scan_end(true, 0);
                    for m in &mut all { m.want = m.seen; m.live = m.seen != 0; }
                    // A new scan number only begins at the next scan: a name from now on belongs to this one.
                }
                _ => {
                    let (s, f) = frame(&mut t);
                    let (mut want, mut now, mut changed) = (Sums::default(), Vec::new(), 0);
                    for m in all.iter().filter(|m| m.live && m.want != 0) {
                        want.textures += 1;
                        let n = m.slices as i64;
                        want.whole += WHOLE * n;
                        let has = |s: u64, k: usize| {
                            let a = (m.va - VA + s * SLAB + MIPS[k].0) / G;
                            let l = &pages[a as usize..=((m.va - VA + s * SLAB + MIPS[k].0 + MIPS[k].1 - 1) / G) as usize];
                            (l.iter().any(|p| *p != NO_PAGE), l.contains(&NO_PAGE))
                        };
                        let named: Vec<usize> = (0..4).filter(|k| m.want >> k & 1 != 0).collect();
                        let paged: Vec<usize> = named.iter().copied().filter(|k| (0..m.slices).any(|s| has(s, *k).0)).collect();
                        let sum = |l: &[usize]| l.iter().map(|k| SIZE[*k] as i64 * n).sum::<i64>();
                        want.named += sum(&named);
                        want.paged += sum(&paged);
                        if paged.is_empty() { want.empty_textures += 1; want.empty += sum(&named); } else {
                            now.push((m.id, paged[0] as u32));
                            want.above += i64::from(paged[0] > named[0]);
                        }
                        want.partly += named.iter().filter(|k| (0..m.slices).any(|s| has(s, **k) == (true, true))).count() as i64;
                        let first = |s: u64| named.iter().copied().find(|k| has(s, *k).0);
                        if m.slices == 2 && first(0) != first(1) {
                            want.mixed += 1;
                            want.mixed_bytes += (0..2).map(|s| paged.iter().filter(|k| !has(s, **k).0).map(|k| SIZE[*k] as i64).sum::<i64>()).sum::<i64>();
                        }
                    }
                    for (id, l) in &now { if firsts.iter().any(|(i, k)| i == id && k != l) { changed += 1; } }
                    assert_eq!(s, want, "seed {seed} step {step}");
                    assert_eq!(f.finer + f.coarser, changed, "seed {seed} step {step}: changes");
                    firsts = now;
                }
            }
        }
    }
}

fn plan(t: &mut Tm) -> Plan { let mut p = Plan::default(); t.plan(u64::MAX, &mut p); p }
/// The edit takes effect: what the host's `mapped` does.
fn edit(t: &mut Tm, va: u64, pages: &[u32]) -> Plan {
    let mut p = Plan { edit: Some(0), ..Plan::default() };
    for id in t.map(va, pages, 0) { t.plan_one(id, true, &mut p); }
    let mut drops = Vec::new();
    t.take_drops(&mut drops);
    t.handed(&drops);
    p
}
fn by_level(t: &mut Tm, va: u64, page_at: impl Fn(u64) -> u32) -> u32 { let id = make(t, va, 1, page_at); t.by_level(id); id }

#[test]
fn due_parts() {
    let mut t = Tm::new();
    // The second page of level 0 is missing.
    let id = by_level(&mut t, VA, |va| if va == VA + G { NO_PAGE } else { ((va - VA) / G) as u32 });
    assert_eq!(t.due(id), 0, "nothing names it");
    t.name(id, 15);
    assert_eq!(t.due(id), 15, "no conversion is planned yet");
    let p = plan(&mut t);
    assert_eq!(t.due(id), 15, "planned, and the host has not queued them");
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0, "a part without a page is not waited for");
    // An edit that is queued in order brings the page.
    t.edit_queued_in_order(VA + G, &[50]);
    assert_eq!(t.due(id), 1, "a queued edit brings the page");
    let p = plan(&mut t);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 1, "a sync before the edit cannot fill it");
    let p = edit(&mut t, VA + G, &[50]);
    assert!(!p.ranges.is_empty());
    assert_eq!(t.due(id), 15, "the conversions of the edit are not handed over yet");
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0);
    // Written again: what is there is old, but it is there.
    t.wrote(50, 15, Writer::Cpu, 0);
    assert_eq!(t.due(id), 0, "a part that was filled once has something");
    // A mip that comes into use later.
    let id = by_level(&mut t, 2 * VA, |va| 100 + ((va - 2 * VA) / G) as u32);
    t.name(id, 12);
    let p = plan(&mut t);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0);
    t.name(id, 1);
    assert_eq!(t.due(id), 1);
    let p = plan(&mut t);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0);
}

#[test]
fn due_parts_at_an_edit_in_order() {
    let mut t = Tm::new();
    // Every part has a page, and an edit in order brings another one for the first: the sync leaves that part to the edit.
    let id = by_level(&mut t, VA, |va| ((va - VA) / G) as u32);
    t.edit_queued_in_order(VA, &[60]);
    t.name(id, 15);
    let p = plan(&mut t);
    assert!(p.ranges.iter().all(|r| r.lo >= G), "{:?}", p.ranges);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 1);
    let p = edit(&mut t, VA, &[60]);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0);
    // An edit in order takes the page away, and another brings one and a third takes it away: nothing comes.
    let id = by_level(&mut t, 2 * VA, |va| 100 + ((va - 2 * VA) / G) as u32);
    t.edit_queued_in_order(2 * VA, &[NO_PAGE]);
    t.name(id, 15);
    let p = plan(&mut t);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0, "the page is about to go");
    t.edit_queued_in_order(2 * VA, &[61]);
    assert_eq!(t.due(id), 1);
    t.edit_queued_in_order(2 * VA, &[NO_PAGE]);
    assert_eq!(t.due(id), 0);
    for to in [NO_PAGE, 61, NO_PAGE] { let p = edit(&mut t, 2 * VA, &[to]); t.handed(&p.ranges); }
    assert_eq!(t.due(id), 0);
    // No longer named by any descriptor: nothing will be converted for it.
    t.edit_queued_in_order(2 * VA, &[62]);
    assert_eq!(t.due(id), 0, "page 61 was there and has been converted: something is there until the next one is");
    let id = by_level(&mut t, 3 * VA, |_| NO_PAGE);
    t.name(id, 15);
    let p = plan(&mut t);
    t.handed(&p.ranges);
    t.edit_queued_in_order(3 * VA, &[63]);
    assert_eq!(t.due(id), 1);
    for _ in 0..4 { t.scan_begin(); t.scan_end(true, 0); }
    assert_eq!(t.due(id), 0);
}

/// The host leaves out what was planned because the page went first: the part has nothing, whether the counters are on or not.
#[test]
fn due_parts_left_out() {
    for count in [false, true] {
        let mut t = Tm::new();
        if count { t.count_levels(); }
        let id = by_level(&mut t, VA, |va| ((va - VA) / G) as u32);
        let h = t.handle(id).unwrap();
        assert!(t.left_out(h, 0, 0).is_none());
        assert!(t.left_out(h, VA + 1, 0).is_none());
        let sync = |t: &mut Tm| { let p = plan(t); t.handed(&p.ranges); };
        let gone = |t: &mut Tm| { let p = edit(t, VA, &[NO_PAGE]); t.handed(&p.ranges); };
        let all = |t: &mut Tm| { for p in 0..G / PART { t.left_out(h, VA + p * PART, PART); } };
        t.name(id, 15);
        sync(&mut t);
        gone(&mut t);
        all(&mut t);
        assert_eq!(t.due(id), 0, "it has no page");
        t.edit_queued_in_order(VA, &[70]);
        assert_eq!(t.due(id), 1, "a page comes, and nothing was ever converted there");
        let p = edit(&mut t, VA, &[70]);
        t.handed(&p.ranges);
        assert_eq!(t.due(id), 0);
        // That one has run. The next one is left out: what the part had before is still there.
        t.wrote(70, 15, Writer::Cpu, 0);
        sync(&mut t);
        gone(&mut t);
        all(&mut t);
        t.edit_queued_in_order(VA, &[71]);
        assert_eq!(t.due(id), 0, "a part that was filled once has something");

        // The host says so late: a new page is there and planned for. That conversion will run, so nothing is due, now or later.
        let mut t = Tm::new();
        if count { t.count_levels(); }
        let id = by_level(&mut t, VA, |va| ((va - VA) / G) as u32);
        let h = t.handle(id).unwrap();
        let all = |t: &mut Tm| { for p in 0..G / PART { t.left_out(h, VA + p * PART, PART); } };
        t.name(id, 15);
        sync(&mut t);
        gone(&mut t);
        let p = edit(&mut t, VA, &[72]);
        t.handed(&p.ranges);
        all(&mut t);
        assert_eq!(t.due(id), 0, "planned from the page that is there");
        // Told once more than was planned (a second level of the same part, after the new plan): it must not wait for good.
        all(&mut t);
        assert_eq!(t.due(id), 0, "hidden for good");
        sync(&mut t);
        assert_eq!(t.due(id), 0);

        // The page is back, but nothing is planned from it yet: due until the next sync.
        let mut t = Tm::new();
        if count { t.count_levels(); }
        let id = by_level(&mut t, VA, |va| ((va - VA) / G) as u32);
        let h = t.handle(id).unwrap();
        t.name(id, 15);
        sync(&mut t);
        gone(&mut t);
        t.map(VA, &[73], 0);
        for p in 0..G / PART { t.left_out(h, VA + p * PART, PART); }
        assert_eq!(t.due(id), 1);
        sync(&mut t);
        assert_eq!(t.due(id), 0);

        // Not by level: only counted, and only when that is on.
        let id = make(&mut t, 2 * VA, 1, |_| 90);
        let h = t.handle(id).unwrap();
        assert_eq!(t.left_out(h, 2 * VA, PART).is_some(), count);
    }
}

#[test]
fn due_parts_of_a_mip_that_went() {
    let mut t = Tm::new();
    let id = by_level(&mut t, VA, |va| ((va - VA) / G) as u32);
    let full = |t: &mut Tm| { let p = plan(t); t.handed(&p.ranges); };
    t.name(id, 15);
    full(&mut t);
    // Level 0 goes out of use, and its storage goes back.
    for _ in 0..4 { scan(&mut t, &[(id, 14)]); }
    let mut gone = Vec::new();
    while t.take_mips(8, 1000, &mut gone) != 0 {}
    t.handed(&gone);
    assert!(!gone.is_empty());
    assert_eq!(t.due(id), 0);
    // In use again, and an edit in order will bring its first page anew: due before the sync, and after it.
    t.edit_queued_in_order(VA, &[70]);
    t.name(id, 1);
    assert_eq!(t.due(id), 1);
    full(&mut t);
    assert_eq!(t.due(id), 1);
    let p = edit(&mut t, VA, &[70]);
    t.handed(&p.ranges);
    assert_eq!(t.due(id), 0);
    // All of it goes back.
    for _ in 0..4 { scan(&mut t, &[]); }
    let mut all = Vec::new();
    t.take_free(8, 1000, &mut all);
    assert_eq!(all.len(), 1);
    assert!(t.freed(id));
    t.edit_queued_in_order(VA, &[71]);
    t.name(id, 15);
    assert_eq!(t.due(id), 15);
    full(&mut t);
    assert_eq!(t.due(id), 1);
}

/// By chance: after a sync and all edits, nothing is due, and what has a page has been put there. Before, `due` names every mip of
/// which a part has a page and nothing in it.
#[test]
fn due_against_a_plain_count() {
    let mut seen = [0u32; 2];
    for seed in 1..=400u64 {
        let mut r = Rnd(seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
        let mut t = Tm::new();
        let mut pages: Vec<u32> = (0..6).map(|g| if r.below(2) == 0 { NO_PAGE } else { g }).collect();
        let id = by_level(&mut t, VA, |a| pages[((a - VA) / G) as usize]);
        let mut put = [0u16; 24];
        let mut edits: Vec<(usize, u32)> = Vec::new();
        let mut want = 0u16;
        let mips_of = |i: u64| MIPS.iter().filter(|m| m.0 < (i + 1) * PART && m.0 + m.1 > i * PART).fold(0u16, |a, m| a | 1 << m.2);
        for step in 0..200 {
            let note = |p: &Plan, pages: &[u32], put: &mut [u16; 24]| for x in &p.ranges {
                for i in x.lo / PART..x.hi.div_ceil(PART) { if pages[i as usize / 4] != NO_PAGE { put[i as usize] |= mips_of(i) & x.mips; } }
            };
            match r.below(5) {
                0 => { let m = 15 << r.below(4) & 15; t.name(id, m); want |= m; }
                1 | 2 => {
                    let (g, to) = (r.below(6) as usize, if r.below(3) == 0 { NO_PAGE } else { 100 + step });
                    t.edit_queued_in_order(VA + g as u64 * G, &[to]);
                    edits.push((g, to));
                }
                3 if !edits.is_empty() => {
                    let (g, to) = edits.remove(0);
                    pages[g] = to;
                    let p = edit(&mut t, VA + g as u64 * G, &[to]);
                    note(&p, &pages, &mut put);
                    t.handed(&p.ranges);
                }
                _ => { let p = plan(&mut t); note(&p, &pages, &mut put); t.handed(&p.ranges); }
            }
            let mut must = 0;
            for i in 0..24usize {
                let page = edits.iter().rev().find(|e| e.0 == i / 4).map_or(pages[i / 4], |e| e.1);
                if page != NO_PAGE { must |= mips_of(i as u64) & want & !put[i]; }
            }
            assert_eq!(t.due(id), must, "seed {seed} step {step}");
            seen[usize::from(must != 0)] += 1;
        }
        for (g, to) in edits { pages[g] = to; let p = edit(&mut t, VA + g as u64 * G, &[to]); t.handed(&p.ranges); }
        let p = plan(&mut t);
        t.handed(&p.ranges);
        assert_eq!(t.due(id), 0, "seed {seed}: it never ends");
    }
    assert!(seen[0] > 1000 && seen[1] > 1000, "{seen:?}");
}

fn us(a: Instant) -> f64 { a.elapsed().as_secs_f64() * 1e6 }
fn timed(t: &mut Tm, what: &str) -> (f64, f64, (Sums, Frame)) {
    let a = Instant::now();
    let list = t.changed_levels();
    let mut most = us(a);
    for some in list.chunks(shared::LOOKS) { let b = Instant::now(); t.look_at(some); most = most.max(us(b)); }
    let b = Instant::now();
    let c = t.level_counts();
    let (all, most) = (us(a), most.max(us(b)));
    println!("{what}: {} textures looked at, {all:.0} us, longest hold {most:.1} us", list.len());
    (all, most, c)
}
/// 85,000 records, 13,000 of them large, as in the game. The longest hold of `state` is one `look_at` of LOOKS textures.
#[test]
fn time_of_a_frame() {
    const N: u64 = 85_000;
    let (mut t, mut off) = (Tm::new(), Tm::new());
    t.count_levels();
    let mut ids = Vec::new();
    for i in 0..N {
        let va = VA + i * 12 * G;   // the average large texture has about 12 pages
        let mips = [(0, 8 * G, 0u32), (8 * G, 2 * G, 1), (10 * G, G, 2), (11 * G, PART, 3)];
        let large = i % 13 < 2;
        let shape = || if large { Shape::new(va, 12 * G, mips) } else { Shape::new(va, G, [(0, G, 0)]) };
        let page = |a: u64| ((a - VA) / G % 200_000) as u32;
        let id = t.add(shape(), 0, i as u32 + 1, page);
        off.add(shape(), 0, i as u32 + 1, page);
        if large { t.watch_levels(id, mips.map(|m| (m.0, m.1, m.2, 0)), arr(&mips.map(|m| m.1)), arr(&mips.map(|m| (m.1 / PART) as u32))); ids.push(id); }
    }
    let all: Vec<u32> = (1..=N as u32).collect();
    timed(&mut t, "nothing named, all new");
    let mut names = |on: bool, mask: u16| { let m = if on { &mut t } else { &mut off }; let a = Instant::now(); for &i in &all { m.name(i, mask); } us(a) };
    let (a, b) = (names(false, 14), names(true, 14));
    let (c, d) = (names(false, 14), names(true, 14));
    println!("85,000 names: first time off {a:.0} us, on {b:.0} us; again off {c:.0} us, on {d:.0} us");
    let r = timed(&mut t, "every large texture named at once");
    assert_eq!(r.2.0.textures as usize, ids.len());
    assert!(r.0 < 200_000.0 && r.1 < 20_000.0, "far too slow");
    for &i in ids.iter().step_by(ids.len() / 300) { t.name(i, 15); }
    let list = t.changed_levels();
    let a = Instant::now(); t.look_at(&list); println!("a busy frame: {} textures looked at, {:.1} us", list.len(), us(a));
    let a = Instant::now(); std::hint::black_box(t.level_counts()); println!("reading the counts: {:.2} us", us(a));
}
