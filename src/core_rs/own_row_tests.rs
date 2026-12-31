//! The rows a descriptor slot gets for itself (`xn_ra_sibling_row`): how long they live, and when their number may be used again.
//! Through the C interface, as gfx uses it. The planted faults are in tests/unit/own_row_mutants.py.
use std::collections::{HashMap, HashSet};

use crate::ffi::*;

type Row = (u32, u32);   // number, generation
struct Ra(*mut XnRa);
impl Drop for Ra { fn drop(&mut self) { unsafe { xn_ra_destroy(self.0) } } }

#[derive(Debug)]
struct Said { rc: i32, row: Row, made: Vec<Row>, cleared: Vec<Row> }

impl Ra {
    fn new(rows: u32) -> Ra { Ra(xn_ra_create(rows)) }
    fn ask(&self, f: impl FnOnce(*mut XnRaEffect, u32, *mut XnRaOut) -> i32) -> Said {
        let mut fx = [XnRaEffect::default(); 2];   // small: a larger answer goes the other way
        let mut out = XnRaOut::default();
        let rc = f(fx.as_mut_ptr(), 2, &mut out);
        let mut s = Said { rc, row: (out.row_id, out.row_gen), made: vec![], cleared: vec![] };
        for i in 0..out.n_effects as usize {
            let e = unsafe { *out.effects.add(i) };
            if e.kind == XN_RA_FX_CLEAR_ROW { s.cleared.push((e.u32_a, e.u32_b)) } else { s.made.push((e.u32_a, e.u32_b)) }
        }
        unsafe { xn_ra_out_free(&mut out) };
        s
    }
    fn texture(&self, n: u64) -> u64 {
        let k = XnRaPlacedKey { va: 0x1_0000_0000 + n * 0x10_0000, bytes: 65536, width: 256, height: 256, format: 87, layout: 0, flags: 0, depth: 1,
                                mips: 1, dim: 3, samples: 1, has_stencil: 0, _pad: [0; 5] };
        let mut out = XnRaOut::default();
        let mut fx = [XnRaEffect::default(); 2];
        assert_eq!(unsafe { xn_ra_create_texture(self.0, &k, 0, 0, 0, fx.as_mut_ptr(), 2, &mut out) }, XN_RA_OK);
        let id = out.tex_id;
        unsafe { xn_ra_out_free(&mut out) };
        id
    }
    fn bind(&self, tex: u64, level: u16) -> Said {
        let v = XnRaViewDesc { format: 87, view_type: 2, base_level: level, levels: 1, base_slice: 0, slices: 1, is_stencil: 0, _pad: [0; 3] };
        self.ask(|f, c, o| unsafe { xn_ra_bind_view_row(self.0, tex, &v, 0, 0, 0, f, c, o) })
    }
    fn own(&self, r: Row) -> Said { self.ask(|f, c, o| unsafe { xn_ra_sibling_row(self.0, r.0, r.1, 1, f, c, o) }) }
    fn shared(&self, r: Row) -> Said { self.ask(|f, c, o| unsafe { xn_ra_sibling_row(self.0, r.0, r.1, 0, f, c, o) }) }
    fn drop_row(&self, r: Row) -> Said { self.ask(|f, c, o| unsafe { xn_ra_drop_row(self.0, r.0, r.1, f, c, o) }) }
    fn release(&self, tex: u64) -> Said { self.ask(|f, c, o| unsafe { xn_ra_release_texture(self.0, tex, f, c, o) }) }
    fn freed(&self, r: Row) { let _ = unsafe { xn_ra_exec_row_freed(self.0, r.0, r.1) }; }
    fn live(&self, r: Row) -> bool { unsafe { xn_ra_row_is_live(self.0, r.0, r.1, std::ptr::null_mut()) != 0 } }
    fn owned(&self) -> u32 { unsafe { xn_ra_own_row_count(self.0) } }
    /// One look at all descriptor heaps, which name these rows, as rt_view_rows_step does it.
    fn look(&self, frame: u64, named: impl Iterator<Item = Row>) {
        unsafe {
            xn_ra_desc_census_begin(self.0);
            for r in named { xn_ra_touch_row(self.0, r.0, r.1); }
            xn_ra_desc_census_end(self.0);
            let _ = xn_ra_note_exact_census(self.0, frame);
        }
    }
    fn reclaim(&self, frame: u64, stale: u32, missed: u32, general: bool) -> Said {
        let (mut a, mut b) = (0, 0);
        self.ask(|f, c, o| unsafe { xn_ra_reclaim_stale_rows(self.0, frame, stale, missed, 4096, general as u32, f, c, o, &mut a, &mut b) })
    }
    fn reclaim_own(&self, frame: u64, stale: u32, missed: u32, most: u32) -> Said {
        let mut n = 0;
        let s = self.ask(|f, c, o| unsafe { xn_ra_reclaim_own_rows(self.0, frame, stale, missed, most, f, c, o, &mut n) });
        assert_eq!(n as usize, s.cleared.len(), "{s:?}");
        s
    }
    fn check(&self) { assert_eq!(unsafe { xn_ra_assert_invariants(self.0) }, XN_RA_OK); }
}
fn new_row(s: &Said) -> Row {
    assert_eq!(s.rc, XN_RA_OK, "{s:?}");
    assert_eq!(s.made, vec![s.row], "a new row has to be told once: {s:?}");
    assert!(s.cleared.is_empty() && s.row.0 != 0 && s.row.1 != 0, "{s:?}");
    s.row
}

#[test]
fn own_row_is_nobody_elses() {
    let ra = Ra::new(32);
    let t = ra.texture(0);
    let s = new_row(&ra.bind(t, 0));
    let l1 = new_row(&ra.bind(t, 1));
    let (p, q) = (new_row(&ra.own(s)), new_row(&ra.own(s)));
    assert!(p.0 != s.0 && q.0 != s.0 && p.0 != q.0, "shared {s:?}, own {p:?} {q:?}");
    let of_own = new_row(&ra.own(p));
    assert!(![s.0, l1.0, p.0, q.0].contains(&of_own.0));
    assert_eq!(ra.owned(), 3);
    for r in [s, p, q, of_own] {
        let got = ra.shared(r);
        assert!(got.rc == XN_RA_OK && got.row == s && got.made.is_empty(), "the shared row of {r:?} is {s:?}: {got:?}");
    }
    let again = ra.bind(t, 0);
    assert!(again.row == s && again.made.is_empty(), "the view has to give its shared row {s:?}: {again:?}");
    ra.check();
    // The shared row has gone: asked for through an own one, the view gets a new one, for the same level.
    assert_eq!(ra.drop_row(s).cleared, vec![s]);
    ra.freed(s);
    let s2 = new_row(&ra.shared(p));
    assert!(![l1.0, p.0, q.0, of_own.0].contains(&s2.0), "own row {s2:?} given out as the shared one");
    assert!(ra.bind(t, 0).row == s2 && ra.shared(q).row == s2 && ra.bind(t, 1).row == l1);
    assert_eq!(ra.owned(), 3);
    // And the end of an own row leaves the shared one where it is.
    assert_eq!(ra.drop_row(p).cleared, vec![p]);
    assert!(ra.drop_row(p).cleared.is_empty(), "cleared twice");
    assert_eq!(ra.owned(), 3, "one that is ending still takes its place");
    ra.freed(p);
    assert_eq!(ra.owned(), 2);
    let again = ra.bind(t, 0);
    assert!(again.row == s2 && again.made.is_empty(), "{s2:?}: {again:?}");
    ra.check();
}

#[test]
fn own_row_ends_with_its_texture() {
    let ra = Ra::new(32);
    let (t, other) = (ra.texture(0), ra.texture(1));
    let (s, o) = (new_row(&ra.bind(t, 0)), new_row(&ra.bind(other, 0)));
    let mut all = vec![s, new_row(&ra.own(s)), new_row(&ra.own(s)), new_row(&ra.own(s))];
    let oo = new_row(&ra.own(o));
    let mut got = ra.release(t).cleared;
    got.sort(); all.sort();
    assert_eq!(got, all, "each row of the texture once, and no others");
    assert!(all.iter().all(|&r| !ra.live(r)) && ra.live(o) && ra.live(oo));
    assert!(ra.release(t).cleared.is_empty());
    assert_eq!(ra.owned(), 4);
    for &r in &all {
        assert!(ra.drop_row(r).cleared.is_empty(), "{r:?} cleared twice");
        for s in [ra.own(r), ra.shared(r)] { assert!(s.rc != XN_RA_OK && s.made.is_empty(), "{r:?} has ended: {s:?}"); }
    }
    for &r in &all { ra.freed(r); }
    assert_eq!(ra.owned(), 1);
    ra.check();
}

#[test]
fn own_row_number_waits_for_the_gpu() {
    let ra = Ra::new(4);   // three rows
    let (t, other) = (ra.texture(0), ra.texture(1));
    let s = new_row(&ra.bind(t, 0));
    let o = new_row(&ra.bind(other, 0));
    let p = new_row(&ra.own(s));
    // Full: an error, and everything there stays as it is.
    let full = ra.own(s);
    assert!(full.rc == XN_RA_ERR_ROW_FULL && full.made.is_empty() && full.cleared.is_empty(), "{full:?}");
    assert!(ra.bind(t, 0).row == s && ra.shared(p).row == s && ra.live(s) && ra.live(p) && ra.live(o) && ra.owned() == 1);
    ra.check();
    assert_eq!(ra.drop_row(p).cleared, vec![p]);
    assert_eq!(ra.own(s).rc, XN_RA_ERR_ROW_FULL, "number used again while the GPU may still read it");
    ra.freed((p.0, p.1.wrapping_add(1)));   // somebody else's end
    assert_eq!(ra.own(s).rc, XN_RA_ERR_ROW_FULL);
    ra.freed(p);
    let p2 = new_row(&ra.own(s));
    assert!(p2.0 == p.0 && p2.1 != p.1, "{p:?} then {p2:?}");
    assert!(!ra.live(p) && ra.live(p2));
    // The generation of before means nothing any more.
    assert!(ra.own(p).rc != XN_RA_OK && ra.shared(p).rc != XN_RA_OK && ra.drop_row(p).cleared.is_empty() && ra.live(p2));
    ra.freed(p); ra.freed(p2);   // the second has not been cleared yet
    assert!(ra.live(p2) && ra.owned() == 1);
    // The shared row has gone and there is no place for a new one.
    assert_eq!(ra.drop_row(s).cleared, vec![s]);
    assert!(ra.shared(p2).rc == XN_RA_ERR_ROW_FULL && ra.live(p2));
    ra.check();
}

#[test]
fn own_rows_leave_room_for_shared_ones() {
    let ra = Ra::new(257);   // 256 rows: at most 32 own ones, and none when only 4 are free
    let mut bound = 0u64;
    let shared = |n: &mut u64| { let t = ra.texture(*n); *n += 1; new_row(&ra.bind(t, 0)) };
    let s = shared(&mut bound);
    let own: Vec<Row> = (0..32).map(|_| new_row(&ra.own(s))).collect();
    assert_eq!(ra.own(s).rc, XN_RA_ERR_ROW_FULL, "more than an eighth");
    shared(&mut bound);
    assert_eq!(ra.drop_row(own[0]).cleared, vec![own[0]]);
    assert_eq!(ra.own(s).rc, XN_RA_ERR_ROW_FULL, "one that is ending still counts");
    ra.freed(own[0]);
    let p = new_row(&ra.own(s));
    for r in own[1..].iter().chain([&p]) { ra.drop_row(*r); ra.freed(*r); }
    assert_eq!(ra.owned(), 0);
    while bound < 251 { shared(&mut bound); }
    new_row(&ra.own(s));                                  // the 252nd
    assert_eq!(ra.own(s).rc, XN_RA_ERR_ROW_FULL, "the last 64th is for shared rows");
    for _ in 0..4 { shared(&mut bound); }
    ra.check();
}

#[test]
fn own_row_that_no_heap_names_is_taken_back() {
    let ra = Ra::new(32);
    let t = ra.texture(0);
    let s = new_row(&ra.bind(t, 0));
    let (named, lost) = (new_row(&ra.own(s)), new_row(&ra.own(s)));
    let mut frame = 10;
    ra.look(frame, [s, named, lost].into_iter());
    for n in 0..4 {
        assert!(ra.reclaim(frame, 120, 4, false).cleared.is_empty(), "taken after {n} looks");
        frame += 50;
        // A word of an earlier generation doesn't hold it.
        ra.look(frame, [s, named, (lost.0, lost.1.wrapping_add(7))].into_iter());
    }
    assert_eq!(ra.reclaim(frame, 120, 4, false).cleared, vec![lost]);
    assert!(ra.live(s) && ra.live(named));
    // Only the slot's own row is named: the shared one goes, the view is then bound anew.
    for _ in 0..5 { frame += 50; ra.look(frame, [named].into_iter()); }
    assert_eq!(ra.reclaim(frame, 120, 4, false).cleared, vec![s]);
    let s2 = new_row(&ra.shared(named));
    assert!(ra.live(named) && s2.0 != named.0 && s2.0 != s.0 && s2.0 != lost.0, "{s2:?}");
    // Nothing of the texture is named: the own row goes also without a brother in a heap, the shared one stays.
    for _ in 0..5 { frame += 50; ra.look(frame, [].into_iter()); }
    assert_eq!(ra.reclaim(frame, 120, 4, false).cleared, vec![named]);
    assert!(ra.live(s2));
    // Too few frames, however many looks.
    let young = new_row(&ra.own(s2));
    for _ in 0..8 { frame += 10; ra.look(frame, [].into_iter()); }
    assert!(ra.reclaim(frame, 120, 4, false).cleared.is_empty() && ra.live(young));
    ra.check();
}
#[test]
fn own_row_alone_is_taken_back() {   // the texture has no other row left
    let ra = Ra::new(32);
    let t = ra.texture(0);
    let s = new_row(&ra.bind(t, 0));
    let p = new_row(&ra.own(s));
    assert_eq!(ra.drop_row(s).cleared, vec![s]);
    for k in 1..=5 { ra.look(k * 50, [].into_iter()); }
    assert_eq!(ra.reclaim(250, 120, 4, false).cleared, vec![p]);
    ra.check();
}

/// As gfxOwnRowReclaim asks for it: 60 frames, 3 looks. A row that one descriptor names stays, for however long and wherever it is in the table.
#[test]
fn own_rows_go_only_when_nobody_names_them() {
    let ra = Ra::new(1025);
    let t = ra.texture(0);
    let s = new_row(&ra.bind(t, 0));
    let own: Vec<Row> = (0..120).map(|_| new_row(&ra.own(s))).collect();
    let mut frame = 0;
    // Each one in turn is named by nobody, the others by one descriptor each; the shared row by none at all.
    for k in 0..own.len() {
        for n in 1..=3 {
            frame += 30;
            ra.look(frame, own.iter().enumerate().filter(|(i, _)| *i > k).map(|(_, r)| *r));
            let got = ra.reclaim_own(frame, 60, 3, 2048).cleared;
            assert_eq!(got, if n == 3 { vec![own[k]] } else { vec![] }, "row {k}, look {n}");
        }
    }
    assert!(ra.live(s) && ra.own(s).rc == XN_RA_OK, "the shared row stays");
    ra.check();
}
#[test]
fn own_rows_named_again_start_anew() {
    let ra = Ra::new(257);
    let s = new_row(&ra.bind(ra.texture(0), 0));
    let p = new_row(&ra.own(s));
    let none = || [].into_iter();
    ra.look(30, none()); ra.look(60, none());
    ra.look(90, [p].into_iter());                         // found at the last moment
    assert!(ra.reclaim_own(90, 60, 3, 2048).cleared.is_empty());
    ra.look(120, none()); ra.look(150, none());
    assert!(ra.reclaim_own(150, 60, 3, 2048).cleared.is_empty(), "two looks");
    unsafe { xn_ra_touch_row(ra.0, p.0, p.1) };           // written into a slot between two looks (keepOwn)
    ra.look(180, none()); ra.look(190, none());
    assert!(ra.reclaim_own(190, 60, 3, 2048).cleared.is_empty(), "touched in between");
    ra.look(200, none());
    assert!(ra.reclaim_own(200, 60, 3, 2048).cleared.is_empty(), "three looks, too few frames");
    // While a look runs, nothing goes: it may be about to find the row.
    ra.look(300, none());
    unsafe { xn_ra_desc_census_begin(ra.0) };
    assert!(ra.reclaim_own(300, 60, 3, 2048).cleared.is_empty(), "a look is running");
    unsafe { xn_ra_desc_census_end(ra.0) };
    assert_eq!(ra.reclaim_own(300, 60, 3, 2048).cleared, vec![p]);
    assert!(ra.reclaim_own(400, 60, 3, 2048).cleared.is_empty());
    ra.freed(p);
    assert_eq!(ra.owned(), 0);
    // A few at a time: each call goes on where the last one stopped, and none is left out.
    let mut own: Vec<Row> = (0..20).map(|_| new_row(&ra.own(s))).collect();
    for k in 0..3 { ra.look(500 + 30 * k, none()); }
    let mut got = vec![];
    for _ in 0..4 { let c = ra.reclaim_own(600, 60, 3, 6).cleared; assert!(c.len() <= 6); got.extend(c); }
    own.sort(); got.sort();
    assert_eq!(got, own);
    ra.check();
}

/// 60 frames are 60 frames: also when the looks come one a frame, and the last one before the touch is long ago.
#[test]
fn own_row_touched_lately_stays() {
    let ra = Ra::new(257);
    let s = new_row(&ra.bind(ra.texture(0), 0));
    let p = new_row(&ra.own(s));
    ra.look(30, [p].into_iter());
    unsafe { xn_ra_note_frame(ra.0, 1000); xn_ra_touch_row(ra.0, p.0, p.1) };
    for f in 1001..1060 {
        ra.look(f, [].into_iter());
        assert!(ra.reclaim_own(f, 60, 3, 256).cleared.is_empty(), "taken {} frames after a touch", f - 1000);
    }
    assert_eq!(ra.reclaim_own(1060, 60, 3, 256).cleared, vec![p]);
    ra.check();
}

struct Rng(u64);
impl Rng { fn n(&mut self, n: usize) -> usize { self.0 ^= self.0 << 13; self.0 ^= self.0 >> 7; self.0 ^= self.0 << 17; (self.0 >> 11) as usize % n } }

#[derive(Clone, Debug)]
struct Has { tex: u64, level: u16, own: bool, seen: u64 }   // seen: the last look that found it, or that was over when it was made

/// Random orders against a list of what must be there. rows: alive; ending: cleared, the GPU may still read them.
fn random_order(seed: u64, steps: usize) -> [u32; 5] {
    let mut g = Rng(seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1);
    let cap = 8 + g.n(57) as u32;
    let ra = Ra::new(cap);
    let (mut texs, mut ntex) = (Vec::<u64>::new(), 0u64);
    let mut rows = HashMap::<Row, Has>::new();
    let mut ending = Vec::<(Row, bool)>::new();
    let mut ever = HashSet::<Row>::new();
    let mut slots: Vec<Row> = vec![(0, 0); 12];
    let (mut frame, mut looks) = (1u64, 0u64);
    let mut did = [0u32; 5];   // own rows made, refused because full, taken back, numbers used again, shared rows bound anew through an own one
    for step in 0..steps {
        let at = |what: &str| format!("seed {seed} step {step}: {what}");
        let full = rows.len() + ending.len() == cap as usize - 1;
        let owned = rows.values().filter(|h| h.own).count() + ending.iter().filter(|e| e.1).count();
        let no_own = full || owned >= (cap as usize - 1).div_ceil(8);   // no table here is big enough for the reserve
        let alive = |r: &HashMap<Row, Has>, g: &mut Rng| { let mut k: Vec<Row> = r.keys().copied().collect(); k.sort(); if k.is_empty() { None } else { Some(k[g.n(k.len())]) } };
        let end = |rows: &mut HashMap<Row, Has>, ending: &mut Vec<(Row, bool)>, c: &[Row]| for r in c {
            let was = rows.remove(r).unwrap_or_else(|| panic!("seed {seed} step {step}: {r:?} cleared, but it isn't there"));
            ending.push((*r, was.own));
        };
        let mut start = |rows: &mut HashMap<Row, Has>, ending: &[(Row, bool)], s: &Said, h: Has| {
            let r = new_row(s);
            assert!(!rows.keys().chain(ending.iter().map(|e| &e.0)).any(|x| x.0 == r.0), "seed {seed} step {step}: number {r:?} is still in use");
            if ever.iter().any(|x| x.0 == r.0) { did[3] += 1; }
            assert!(ever.insert(r), "seed {seed} step {step}: {r:?} was there before");
            rows.insert(r, h);
            r
        };
        match g.n(15) {
            0 if texs.len() < 6 => { texs.push(ra.texture(ntex)); ntex += 1; }
            k @ (1 | 2 | 14) if !texs.is_empty() => {   // the shared row of a view: asked for by the view, or through any row of it
                // 14: if there is one, an own row whose shared row is gone
                let lone: HashMap<Row, Has> = rows.iter().filter(|(_, h)| h.own && !rows.values().any(|o| !o.own && o.tex == h.tex && o.level == h.level)).map(|(r, h)| (*r, h.clone())).collect();
                let through = if k == 14 { alive(if lone.is_empty() { &rows } else { &lone }, &mut g) } else { None };
                let (tex, level) = through.map_or_else(|| (texs[g.n(texs.len())], g.n(3) as u16), |r| (rows[&r].tex, rows[&r].level));
                let s = through.map_or_else(|| ra.bind(tex, level), |r| ra.shared(r));
                let there = rows.iter().find(|(_, h)| h.tex == tex && h.level == level && !h.own).map(|(r, _)| *r);
                let r = match there {
                    Some(r) => { assert!(s.rc == XN_RA_OK && s.row == r && s.made.is_empty(), "{}", at(&format!("shared row {r:?}, got {s:?}"))); r }
                    None if full => { assert_eq!(s.rc, XN_RA_ERR_ROW_FULL, "{}", at("full")); continue; }
                    None => { let r = start(&mut rows, &ending, &s, Has { tex, level, own: false, seen: looks }); did[4] += through.is_some() as u32; r }
                };
                rows.get_mut(&r).unwrap().seen = looks;
                let k = g.n(slots.len()); slots[k] = r;
            }
            3..=6 => if let Some(of) = alive(&rows, &mut g) {
                let s = ra.own(of);
                if no_own { assert!(s.rc == XN_RA_ERR_ROW_FULL && s.made.is_empty(), "{}", at(&format!("full, got {s:?}"))); did[1] += 1; continue; }
                let h = Has { own: true, seen: looks, ..rows[&of].clone() };
                let p = start(&mut rows, &ending, &s, h);
                did[0] += 1;
                if g.n(8) == 0 { let s = ra.drop_row(p); assert_eq!(s.cleared, vec![p]); end(&mut rows, &mut ending, &s.cleared); }   // not staged: dropped at once
                else { let k = g.n(slots.len()); slots[k] = p; }
            },
            7 => { let k = g.n(slots.len()); slots[k] = (0, 0); }
            8 => { let (a, b) = (g.n(slots.len()), g.n(slots.len())); slots[a] = slots[b]; }   // a plain memory copy: nobody is told
            9 | 10 if !ending.is_empty() => { let k = g.n(ending.len()); ra.freed(ending.swap_remove(k).0); }
            11 if !texs.is_empty() && g.n(2) == 0 => {
                let k = g.n(texs.len());
                let tex = texs.swap_remove(k);
                let mut want: Vec<Row> = rows.iter().filter(|(_, h)| h.tex == tex).map(|(r, _)| *r).collect();
                let mut s = ra.release(tex);
                want.sort(); s.cleared.sort();
                assert_eq!(s.cleared, want, "{}", at("rows that end with their texture"));
                end(&mut rows, &mut ending, &s.cleared);
            }
            12 => {
                frame += 1 + g.n(80) as u64;
                ra.look(frame, slots.iter().copied().filter(|r| r.0 != 0));
                looks += 1;
                for r in &slots { if let Some(h) = rows.get_mut(r) { h.seen = looks; } }
            }
            13 => {
                if g.n(2) == 0 {                          // the own rows alone
                    let s = ra.reclaim_own(frame, 0, 3, 2048);
                    for r in &s.cleared { assert!(rows.get(r).is_some_and(|h| h.own && looks - h.seen >= 3), "{}", at(&format!("{r:?} taken back, {looks} looks: {:?}", rows.get(r)))); }
                    for (r, h) in &rows { assert!(!h.own || looks - h.seen < 3 || s.cleared.contains(r), "{}", at(&format!("own row {r:?} named by nobody, but kept: {h:?}"))); }
                    did[2] += s.cleared.len() as u32;
                    end(&mut rows, &mut ending, &s.cleared);
                    continue;
                }
                let s = ra.reclaim(frame, 0, 4, g.n(4) == 0);
                for r in &s.cleared {
                    assert!(rows.get(r).is_some_and(|h| looks - h.seen >= 4), "{}", at(&format!("{r:?} taken back too early, {looks} looks: {:?}", rows.get(r))));
                    did[2] += rows[r].own as u32;
                }
                // And no own row is left behind, whether another row of its texture is named or not.
                for (r, h) in &rows { assert!(!h.own || looks - h.seen < 4 || s.cleared.contains(r), "{}", at(&format!("own row {r:?} named by nobody, but kept: {h:?}"))); }
                end(&mut rows, &mut ending, &s.cleared);
            }
            _ => {}
        }
        for &r in &ever { assert_eq!(ra.live(r), rows.contains_key(&r), "{}", at(&format!("{r:?} alive?"))); }
        assert_eq!(ra.owned() as usize, rows.values().filter(|h| h.own).count() + ending.iter().filter(|e| e.1).count(), "{}", at("own rows counted"));
        ra.check();
    }
    did
}
#[test]
fn own_row_random_orders() {
    let mut sum = [0u32; 5];
    for seed in 1..=400 { let d = random_order(seed, 300); for k in 0..5 { sum[k] += d[k]; } }
    println!("own rows: {} made, {} refused because full, {} taken back, {} numbers used again, {} shared rows bound anew", sum[0], sum[1], sum[2], sum[3], sum[4]);
    assert!(sum.iter().all(|&n| n > 100), "the orders don't reach everything: {sum:?}");
}
