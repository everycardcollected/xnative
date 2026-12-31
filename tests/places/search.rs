//! `take` finds the same places as the slow way, which sorts all heaps and walks every hole (core_sorting.rs). search [--seeds N]: the same random
//! calls to both; every answer, heap and hole equal, and the kept orders right, after each. search --time: ns for each take and give, both, with as
//! much in the heaps as in the game (31,700 places, 2,080 MiB, 71 to 103 heaps of 32 MiB, 220 to 1,160 MiB free); judges only the answers. ASSUMED:
//! the mix of sizes and which texture goes next.
#[path = "../../src/core_rs/places/core.rs"] #[allow(dead_code)] mod core;
#[path = "core_sorting.rs"] #[allow(dead_code)] mod sorting;
use crate::core as new;
use crate::sorting as old;
use std::collections::{BTreeMap, VecDeque};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::time::Instant;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 { self.0 ^= self.0 << 13; self.0 ^= self.0 >> 7; self.0 ^= self.0 << 17; self.0 }
    fn to(&mut self, n: u64) -> u64 { (self.next() >> 11) % n }
}
/// What the runs came past; each must have happened.
#[derive(Default, Debug)]
struct Seen { takes: u64, no_room: u64, aligned: u64, gives: u64, added: u64, returned: u64, moves: u64, emptied: u64, stuck: u64, same_fill: u64 }

fn same<T: PartialEq + std::fmt::Debug>(what: &'static str, step: u32, a: T, b: T) -> Result<T, (&'static str, String)> {
    if a == b { Ok(a) } else { Err((what, format!("step {step}: new {a:?}, old {b:?}"))) }
}
fn run(seed: u64, seen: &mut Seen) -> Result<(), (&'static str, String)> {
    let mut g = Rng(seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1);
    let units = [16, 64, 256, 4096][g.to(4) as usize];
    let (mut a, mut b) = (new::Places::new(units * new::UNIT), old::Places::new(units * new::UNIT));
    let groups = 1 + g.to(3) as u32;
    let aligned = g.to(2) == 0;
    let most = [units, units / 4, 4][g.to(3) as usize];
    let (mut live, mut ticket, mut now) = (Vec::new(), 1u64, 1u64);
    for step in 0..400 {
        // First more comes than goes, then the other way round, again and again.
        let more = step / 50 % 2 == 0;
        match g.to(20) {
            0..=9 if more || g.to(4) == 0 => {
                let bytes = 1 + g.to(most * new::UNIT);
                let align = if aligned { [1, 128, 256, 1024, 4096][g.to(5) as usize] } else { 128 };
                let (group, tag) = (g.to(groups as u64) as u32, step);
                let l = same("lease", step, a.take(bytes, align, group, tag), b.take(bytes, align, group, tag))?;
                match l {
                    Some(l) => { live.push(l); seen.takes += 1; seen.aligned += (align > 128) as u64; }
                    None => { seen.no_room += 1; if a.heaps().len() < 12 { same("heap", step, a.heap_add(true), b.heap_add(true))?; seen.added += 1; } }
                }
            }
            0..=13 if !live.is_empty() => {
                let l = live.swap_remove(g.to(live.len() as u64) as usize);
                ticket += 1;
                let at = [ticket, 0, ticket / 2, 0];
                a.let_go(l, new::Holder::Texture, &at);
                b.let_go(l, old::Holder::Texture, &at);
                seen.gives += 1;
            }
            14 | 15 => { let t = ticket - g.to(3).min(ticket); a.advance(&[t; 4]); b.advance(&[t; 4]); }
            16 => if same("heap", step, a.heap_wanted(), b.heap_wanted())? { same("heap", step, a.heap_add(false), b.heap_add(false))?; seen.added += 1; },
            17 => seen.returned += same("heap", step, a.heap_return(), b.heap_return())?.is_some() as u64,
            18 => {
                now += [1, 30, 700][g.to(3) as usize];
                let max = 1 + g.to(8) as usize;
                type Moves = Vec<(u64, u64, u32)>;
                let x: Moves = a.movable(now, max, units * 64).iter().map(|m| (m.lease, m.bytes, m.tag)).collect();
                let y: Moves = b.movable(now, max, units * 64).iter().map(|m| (m.lease, m.bytes, m.tag)).collect();
                seen.moves += same("move", step, x, y)?.len() as u64;
            }
            _ => {}
        }
        if let Some(&l) = live.last() { same("place", step, a.place(l).map(|p| (p.heap, p.at, p.bytes)), b.place(l).map(|p| (p.heap, p.at, p.bytes)))?; }
        let heaps = same("place", step, a.heaps(), b.heaps())?;
        let mut fills = BTreeMap::new();
        for &(i, used) in &heaps { same("hole", step, a.holes(i), b.holes(i))?; *fills.entry(used).or_insert(0) += 1; }
        seen.same_fill += fills.iter().any(|f| *f.0 > 0 && *f.1 > 1) as u64;
        if !a.in_order() { return Err(("order", format!("step {step}"))); }
        let holes: usize = heaps.iter().map(|h| b.holes(h.0).len()).sum();   // only the new one counts them
        same("count", step, format!("{:?}", a.stats()).replace(&format!(" holes: {holes},"), ""), format!("{:?}", b.stats()))?;
    }
    seen.emptied += a.stats().emptied;
    seen.stuck += a.stats().stuck;
    Ok(())
}

const KIB: u64 = 1 << 10;
/// The same calls on both sides, a frame's worth at a time, with the clock around all takes or all gives of a frame.
macro_rules! side { ($name:ident, $m:ident) => {
    struct $name { p: $m::Places, live: Vec<u64>, wait: VecDeque<Vec<u64>>, take: Vec<f64>, give: Vec<f64> }
    impl $name {
        fn new() -> $name { $name { p: $m::Places::new(32 << 20), live: Vec::new(), wait: VecDeque::new(), take: Vec::new(), give: Vec::new() } }
        fn frame(&mut self, now: u64, jobs: &[(usize, u64)], timed: bool) {
            let mut gone = Vec::new();
            for m in self.p.movable(now, 64, 8 << 20) {
                let l = loop { if let Some(l) = self.p.take(m.bytes, 128, 0, m.tag) { break l; } self.p.heap_add(true); };
                gone.push(std::mem::replace(&mut self.live[m.tag as usize], l));
            }
            let mut got = Vec::with_capacity(jobs.len());
            let t = Instant::now();
            for &(tag, bytes) in jobs {
                got.push(loop { if let Some(l) = self.p.take(bytes, 128, 0, tag as u32) { break l; } self.p.heap_add(true); });
            }
            if timed { self.take.push(t.elapsed().as_nanos() as f64 / jobs.len() as f64); }
            for (&(tag, _), l) in jobs.iter().zip(got) {
                if tag == self.live.len() { self.live.push(l); } else { gone.push(std::mem::replace(&mut self.live[tag], l)); }
            }
            self.wait.push_back(gone);
            if self.wait.len() > 3 {
                let gone = self.wait.pop_front().expect("one");
                let t = Instant::now();
                for &l in &gone { self.p.let_go(l, $m::Holder::Texture, &[0; 4]); }
                self.p.advance(&[0; 4]);
                if timed && !gone.is_empty() { self.give.push(t.elapsed().as_nanos() as f64 / gone.len() as f64); }
            }
            while self.p.heap_return().is_some() {}
        }
    }
} }
side!(New, new);
side!(Old, old);
fn time() {
    let mut g = Rng(0x1234_5678_9abc_def1);
    let size = |g: &mut Rng, tag: usize| if tag % 100 < 38 { [22, 43, 87, 171, 341][g.to(5) as usize] * KIB } else { [1, 4, 16, 22, 43, 64][g.to(6) as usize] * KIB };
    let (mut a, mut b) = (New::new(), Old::new());
    let all = 31_700;
    let load: Vec<(usize, u64)> = (0..all).map(|t| (t, size(&mut g, t))).collect();
    let mut now = 0;
    for part in load.chunks(200) { now += 1; a.frame(now, part, false); b.frame(now, part, false); }
    println!("textures a frame |  take ns: old    new | give ns: old    new | places   MiB heaps  free MiB, holes a heap: mean most");
    for (n, frames) in [(70, 2000), (430, 200)] {
        for v in [&mut a.take, &mut a.give, &mut b.take, &mut b.give] { v.clear(); }
        for f in 0..frames {
            let mut jobs: Vec<(usize, u64)> = Vec::new();
            for _ in 0..n { let t = g.to(all as u64) as usize; if jobs.iter().all(|j| j.0 != t) { jobs.push((t, size(&mut g, t))); } }
            now += 1;
            let timed = f >= frames / 2;
            if f % 2 == 0 { a.frame(now, &jobs, timed); b.frame(now, &jobs, timed); } else { b.frame(now, &jobs, timed); a.frame(now, &jobs, timed); }
            assert!(a.live == b.live && a.p.heaps() == b.p.heaps(), "other places");
        }
        let mid = |v: &mut Vec<f64>| { v.sort_by(f64::total_cmp); v[v.len() / 2] };
        let s = a.p.stats();
        let holes: Vec<usize> = a.p.heaps().iter().map(|h| a.p.holes(h.0).len()).collect();
        println!("{n:16} | {:12.0} {:6.0} | {:12.0} {:6.0} | {} {:5} {:5} {:9} {:21} {:4}", mid(&mut b.take), mid(&mut a.take), mid(&mut b.give), mid(&mut a.give),
            s.places, s.place_bytes >> 20, s.heaps, s.free_bytes >> 20, holes.iter().sum::<usize>() / holes.len(), holes.iter().max().expect("a heap"));
    }
    for (l, i) in a.live.iter().zip(0..) { assert_eq!(a.p.place(*l).map(|p| (p.heap, p.at)), b.p.place(*l).map(|p| (p.heap, p.at)), "texture {i}"); }
}
fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.iter().any(|a| a == "--time") { return time(); }
    let seeds = args.iter().position(|a| a == "--seeds").map_or(20_000, |i| args[i + 1].parse().expect("a number"));
    std::panic::set_hook(Box::new(|_| {}));
    let (mut seen, mut bad) = (Seen::default(), BTreeMap::<&str, (u64, u64, String)>::new());
    for seed in 1..=seeds {
        let r = catch_unwind(AssertUnwindSafe(|| run(seed, &mut seen))).unwrap_or_else(|_| Err(("panic", String::new())));
        if let Err((what, how)) = r { bad.entry(what).or_insert((0, seed, how)).0 += 1; }
    }
    for (what, (n, seed, how)) in &bad { println!("FAIL {what} {n} times, first seed {seed}: {how}"); }
    println!("{seeds} seeds, {seen:?}");
    if !bad.is_empty() { std::process::exit(1); }
    let Seen { takes, no_room, aligned, gives, added, returned, moves, emptied, stuck, same_fill } = seen;
    assert!([takes, no_room, aligned, gives, added, returned, moves, emptied, stuck, same_fill].iter().all(|&n| n > 0), "something never happened");
    println!("search: ok");
}
