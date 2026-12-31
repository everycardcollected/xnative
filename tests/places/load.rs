//! The shared heaps after a city has loaded: 12,700 large textures start whole (8.6 GiB), shrink to 1.1 GiB in all and lie between 20,400 small ones
//! (0.5 GiB). load: every heap size, with and without moving, prints. load --check: the setting the game uses; heaps at most 1.3 times what is used,
//! 300 frames after loading and from then on. The counts and sums are the game's, also that 10 textures a frame become finer, 31 coarser, and 72
//! storages are freed. ASSUMED: the order in which they are made, the mix of sizes, which of them change later.
#[path = "../../src/core_rs/places/core.rs"] #[allow(dead_code)] mod core;
use crate::core::{Holder, Lease, Places, LINES};
use std::collections::VecDeque;

const KIB: u64 = 1 << 10;
const MIB: u64 = 1 << 20;
const LARGE: u64 = 12_700;
const SMALL: u64 = 20_400;
const FRAMES: u64 = 1_500;
const GPU: u64 = 3;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 { self.0 ^= self.0 << 13; self.0 ^= self.0 >> 7; self.0 ^= self.0 << 17; self.0 }
    fn to(&mut self, n: u64) -> u64 { (self.next() >> 11) % n }
}
#[derive(Copy, Clone)] struct Tex { whole: u64, now: u64, lease: Lease }
#[derive(Copy, Clone)] struct Set { heap: u64, moving: bool }
struct Sim { p: Places, set: Set, t: Vec<Tex>, wait: VecDeque<(u64, Lease)>, now: u64, moved: u64, moves: u64, most: u64 }
/// A large texture's bytes from level `k` on: a third more than that level.
fn bytes(whole: u64, k: u64) -> u64 { (whole >> (2 * k)).max(22 * KIB) }

impl Sim {
    fn place(&mut self, i: usize, n: u64) {
        let old = self.t[i].lease;
        let l = loop { match self.p.take(n, 128, 0, i as u32) { Some(l) => break l, None => { self.p.heap_add(true); } } };
        self.t[i] = Tex { now: n, lease: l, ..self.t[i] };
        if old != 0 { self.wait.push_back((self.now + GPU, old)); }
    }
    fn frame(&mut self) {
        self.now += 1;
        while self.wait.front().is_some_and(|w| w.0 <= self.now) {
            let l = self.wait.pop_front().expect("one").1;
            self.p.let_go(l, Holder::Texture, &[0; LINES]);
        }
        self.p.advance(&[0; LINES]);
        while self.p.heap_return().is_some() {}
        if self.set.moving && self.now > 1 {
            for m in self.p.movable(self.now, 64, 8 * MIB) {
                let (i, n) = (m.tag as usize, m.bytes);
                if self.t[i].lease != m.lease { continue; }   // it has moved since
                let now = self.t[i].now;
                self.place(i, now);
                self.moved += n;
                self.moves += 1;
            }
        }
    }
}
fn flight(set: Set, seed: u64) -> (f64, f64) {
    let mut g = Rng(seed);
    let mut s = Sim { p: Places::new(set.heap), set, t: Vec::new(), wait: VecDeque::new(), now: 0, moved: 0, moves: 0, most: 0 };
    // Loading: no frame is drawn, but the GPU goes on and what has shrunk is free again.
    let mut whole = VecDeque::new();
    let all = LARGE + SMALL;
    for i in 0..all {
        let large = g.to(all) < LARGE;
        let n = if large { [170 * KIB, 341 * KIB, 683 * KIB, 1366 * KIB][[0, 1, 1, 2, 2, 2, 3][g.to(7) as usize]] } else { [KIB, 4 * KIB, 16 * KIB, 22 * KIB, 43 * KIB, 64 * KIB][g.to(6) as usize] };
        s.t.push(Tex { whole: if large { n } else { 0 }, now: 0, lease: 0 });
        s.place(i as usize, n);
        if large { whole.push_back(i as usize); }
        // 70 percent of the textures are there before the first ones shrink: 6.4 GiB at the worst moment.
        if whole.len() as u64 > LARGE * 7 / 10 && let Some(k) = whole.pop_front() { let n = bytes(s.t[k].whole, 1 + g.to(3)); s.place(k, n); }
        if i % 64 == 0 { while let Some(w) = s.wait.pop_front() { s.p.let_go(w.1, Holder::Texture, &[0; LINES]); } s.p.advance(&[0; LINES]); }
        s.most = s.most.max(s.p.stats().heap_bytes * (i % 256 == 0) as u64);
    }
    while let Some(k) = whole.pop_front() { let n = bytes(s.t[k].whole, 1 + g.to(3)); s.place(k, n); }
    let ratio = |s: &Sim| { let x = s.p.stats(); x.heap_bytes as f64 / x.place_bytes as f64 };
    let (mut at, mut worst) = ([0.0; 3], 0.0f64);
    for f in 0..FRAMES {
        s.frame();
        for k in 0..41 {
            let i = loop { let i = g.to(all) as usize; if s.t[i].whole != 0 { break i; } };
            let level = if k < 10 { g.to(2) } else { 1 + g.to(3) };
            let n = bytes(s.t[i].whole, level);
            if n != s.t[i].now { s.place(i, n); }
        }
        for _ in 0..30 { let i = g.to(all) as usize; if s.t[i].whole == 0 { let n = s.t[i].now; s.place(i, n); } }   // one dies, one is born
        if f == 0 { at[0] = ratio(&s); }
        if f == 300 { at[1] = ratio(&s); }
        if f >= 300 { worst = worst.max(ratio(&s)); }
    }
    at[2] = ratio(&s);
    let x = s.p.stats();
    println!("{:>4} {:>6} | {:6} {:5} | {:5.2} {:5.2} {:5.2} {:5.2} | {:6} {:5} {:5} {:5} | {:6} {:7} | {:?}", set.heap / MIB, set.moving, s.most / MIB, s.most / set.heap,
        at[0], at[1], at[2], worst, x.place_bytes / MIB, x.heaps, x.made, x.stuck, s.moved / MIB, s.moves, x.fill);
    (at[1], worst)
}
fn main() {
    println!("heap moving |  worst heaps | heaps/used: loaded, 300 frames, end, worst from 300 on | used MiB, heaps, made, stuck | moved MiB, textures | under 1/4, 1/2, 3/4, fuller");
    if std::env::args().any(|a| a == "--check") {
        for seed in 1..=8 {
            let (a, b) = flight(Set { heap: 32 * MIB, moving: true }, seed * 0x9E37_79B9);
            assert!(a <= 1.3 && b <= 1.3, "heaps are {a:.2} times what is used 300 frames after loading, {b:.2} at worst from then on");
        }
        println!("load: ok");
        return;
    }
    for moving in [false, true] { for heap in [4, 8, 16, 32, 64] { flight(Set { heap: heap * MIB, moving }, 0x1234_5678); } }
}
