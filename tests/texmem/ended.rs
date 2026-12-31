//! `Stats::refilled` also counts a texture that was removed and came back over unchanged memory. What the core
//! remembers for that is bounded, and changes nothing else it does.
#![allow(dead_code)]
#[path = "../../src/core_rs/texmem/core.rs"] mod core;
use core::*;

type Tm = TexMem<u32>;
const VA: u64 = 1 << 32;
fn shape(va: u64, granules: u64) -> Shape { Shape::new(va, granules * GRANULE, [(0, granules * GRANULE, 0)]) }
/// Names the texture and converts it: (converted, refilled) bytes.
fn conv(t: &mut Tm, id: u32) -> (u64, u64) {
    let (a, mut p) = (t.stats(), Plan::default());
    t.name(id, 1);
    t.plan(u64::MAX, &mut p);
    t.handed(&p.ranges);
    let b = t.stats();
    (b.converted - a.converted, b.refilled - a.refilled)
}

#[test]
fn a_removed_texture_that_comes_back() {
    let mut t = Tm::new();
    let id = t.add(shape(VA, 1), 7, 1, |_| 5);
    assert_eq!(conv(&mut t, id), (GRANULE, 0));
    t.remove(id);
    let other = t.add(shape(VA, 1), 8, 2, |_| 5);
    assert_eq!(conv(&mut t, other), (GRANULE, 0), "another kind");
    t.remove(other);   // it lies on the same page, and would be converted with the others
    let id = t.add(shape(VA, 1), 7, 3, |_| 5);
    assert_eq!(conv(&mut t, id), (GRANULE, GRANULE), "same pages and versions");
    t.wrote(5, 1, Writer::Cpu, 0);
    assert_eq!(conv(&mut t, id), (PART, 0), "written after it came back");
    t.remove(id);
    t.wrote(5, 1, Writer::Cpu, 0);
    let id = t.add(shape(VA, 1), 7, 4, |_| 5);
    assert_eq!(conv(&mut t, id), (GRANULE, GRANULE - PART), "one part written meanwhile");
    t.remove(id);
    // Removed again before anyone used it: still remembered.
    let id = t.add(shape(VA, 1), 7, 5, |_| 5);
    t.remove(id);
    let id = t.add(shape(VA, 1), 7, 6, |_| 5);
    assert_eq!(conv(&mut t, id), (GRANULE, GRANULE), "unused in between");
    t.remove(id);
    let id = t.add(shape(VA, 1), 7, 7, |_| 6);
    assert_eq!(conv(&mut t, id), (GRANULE, 0), "another page");
    assert_eq!(t.stats().forgotten, 0);
}

#[test]
fn it_forgets_the_oldest_beyond_the_bound_and_says_so() {
    let mut t = Tm::new();
    let n = (ENDED_PARTS / PARTS / 4) as u64;   // four fit
    let va = |i: u64| VA + i * n * GRANULE;
    let page = |va: u64| ((va - VA) / GRANULE) as u32;
    let mut h = 0;
    let mut round = |t: &mut Tm, i: u64| {
        h += 1;
        let id = t.add(shape(va(i), n), 0, h, page);
        let got = conv(t, id);
        t.remove(id);
        got
    };
    let all = n * GRANULE;
    for i in 0..4 { assert_eq!(round(&mut t, i), (all, 0)); }
    assert_eq!(t.stats().forgotten, 0, "four fit");
    assert_eq!(round(&mut t, 0), (all, all));                    // now texture 1 is the oldest
    assert_eq!(round(&mut t, 4), (all, 0));
    assert_eq!(t.stats().forgotten, all, "one fell out");
    for i in [0, 2, 3, 4] { assert_eq!(round(&mut t, i), (all, all), "texture {i} is still known"); }
    assert_eq!(t.stats().forgotten, all);
    assert_eq!(round(&mut t, 1), (all, 0), "the forgotten one");
    assert_eq!(t.stats().forgotten, 2 * all);
}

/// Two cores get the same calls; only the second one's textures had been there before. The plans must be equal.
#[test]
fn what_is_remembered_decides_nothing() {
    let run = |known: bool| {
        let mut t = Tm::new();
        let old = t.add(shape(VA, 2), if known { 7 } else { 9 }, 1, |va| (va / GRANULE % 64) as u32);
        conv(&mut t, old);
        t.remove(old);
        let id = t.add(shape(VA, 2), 7, 2, |va| (va / GRANULE % 64) as u32);
        let mut log = Vec::new();
        let mut step = |t: &mut Tm, name: bool| {
            let mut p = Plan::default();
            if name { t.name(id, 1); }
            t.plan(u64::MAX, &mut p);
            t.handed(&p.ranges);
            log.push(format!("{:?} {:?} {:?}", p.arm, p.exports, p.ranges));
        };
        step(&mut t, true);
        t.wrote(0, 2, Writer::Raw, 3);
        step(&mut t, false);
        let mut free = Vec::new();
        for _ in 0..3 { t.scan_begin(); t.scan_end(true, 4); }
        t.take_free(9, 4, &mut free);
        assert_eq!(free.len(), 1);
        assert!(t.freed(id));
        step(&mut t, true);
        let s = t.stats();
        (log, s.refilled, Stats { refilled: 0, ..s })
    };
    let (new, back) = (run(false), run(true));
    assert_eq!((&new.0, new.2), (&back.0, back.2));
    assert_eq!(back.1 - new.1, 2 * GRANULE, "only the count differs");
}
