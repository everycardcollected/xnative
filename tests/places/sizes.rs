//! How much of the shared heaps lies free after a flight over a city, for different heap sizes and groupings. ASSUMED: the mix of sizes and how long
//! textures live. It fits what is known of the game: about 35,000 small textures in use, 140,000 that died in 2,443 frames, 39 of 67 compressed,
//! compressed ones 44 KiB and others 13 KiB on average.
#[path = "../../src/core_rs/places/core.rs"] #[allow(dead_code)] mod core;
use crate::core::{Holder, Lease, Places, LINES};
use std::cmp::Reverse;
use std::collections::{BinaryHeap, VecDeque};

const KIB: u64 = 1 << 10;
const MIB: f64 = (1 << 20) as f64;
/// (bytes, weight). Compressed below 128 KiB: 32 to 256 texels with mips, 4 and 8 bits per texel.
const BC: &[(u64, u64)] = &[(1_152, 5), (5_632, 10), (11_264, 15), (22_528, 15), (43_776, 25), (87_424, 30)];
const PLAIN: &[(u64, u64)] = &[(KIB, 35), (4 * KIB, 20), (16 * KIB, 25), (22 * KIB, 12), (64 * KIB, 8)];
const FRAMES: u64 = 2_443;
/// Two scans of 1.2 frames, the GPU, and the next look.
const TO_FREE: u64 = 5;
const LIVE: u64 = 35_000;
const PER_FRAME: u64 = 57;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 { self.0 ^= self.0 << 13; self.0 ^= self.0 >> 7; self.0 ^= self.0 << 17; self.0 }
    fn to(&mut self, n: u64) -> u64 { (self.next() >> 11) % n }
    fn size(&mut self) -> u64 {
        let mix = if self.to(67) < 39 { BC } else { PLAIN };
        let mut x = self.to(100);
        for &(b, w) in mix { if x < w { return b; } x -= w; }
        unreachable!()
    }
}
#[derive(Copy, Clone, Debug)]
enum Life {
    /// Most go with their area, one in ten stays much longer.
    Areas,
    /// Each by itself, in no order: the worst for heaps.
    Alone,
}

struct Run {
    p: Places, now: u64, die: BinaryHeap<Reverse<(u64, Lease)>>, wait: VecDeque<(u64, Lease)>, asked: Option<u64>,
    live: u64, dead: u64, takes: u64, ns: u128, slowest: u128, by_size: bool,
}
impl Run {
    fn make(&mut self, bytes: u64, until: u64) {
        let group = if self.by_size { 64 - bytes.leading_zeros() } else { 0 };
        let t = std::time::Instant::now();
        let l = loop { match self.p.take(bytes, 128, group, 0) { Some(l) => break l, None => { self.p.heap_add(true); } } };
        let ns = t.elapsed().as_nanos();
        self.ns += ns;
        self.slowest = self.slowest.max(ns);
        self.takes += 1;
        self.live += self.p.place(l).expect("a place").bytes;
        self.die.push(Reverse((until, l)));
    }
    fn frame(&mut self) {
        self.now += 1;
        // The worker's heap is there one frame after it was asked for.
        if self.asked.is_some_and(|at| at < self.now) { self.p.heap_add(false); self.asked = None; }
        while let Some(&Reverse((at, l))) = self.die.peek() {
            if at > self.now { break; }
            self.die.pop();
            let b = self.p.place(l).expect("a place").bytes;
            self.live -= b;
            self.dead += b;
            self.wait.push_back((self.now + TO_FREE, l));
        }
        while self.wait.front().is_some_and(|w| w.0 <= self.now) {
            let l = self.wait.pop_front().expect("one").1;
            self.dead -= self.p.place(l).expect("a place").bytes;
            self.p.let_go(l, Holder::Texture, &[0; LINES]);
        }
        self.p.advance(&[0; LINES]);
        while self.p.heap_return().is_some() {}
    }
    fn ask(&mut self) { if self.p.heap_wanted() { self.asked = Some(self.now); } }
}

fn flight(life: Life, heap_mib: u64, by_size: bool, half: bool) {
    let mut g = Rng(0x1234_5678_9abc_def1);
    let mut r = Run { p: Places::new(heap_mib << 20), now: 0, die: BinaryHeap::new(), wait: VecDeque::new(), asked: None,
                      live: 0, dead: 0, takes: 0, ns: 0, slowest: 0, by_size };
    let mean = LIVE / PER_FRAME;
    let (mut most, mut due) = (0, 0);
    let mut area = 1_000;
    for f in 0..FRAMES + mean {
        r.frame();
        // Textures come in areas of 300 to 1,700, on average PER_FRAME in a frame.
        due += PER_FRAME;
        if due >= area {
            due -= area;
            let end = r.now + mean / 4 + g.to(mean * 6 / 10);
            for _ in 0..area {
                let until = match life {
                    Life::Areas => if g.to(10) == 0 { r.now + 1 + g.to(mean * 10) } else { end + g.to(20) },
                    Life::Alone => r.now + 1 + g.to(mean * 2),
                };
                let b = g.size();
                r.make(b, until);
            }
            area = 300 + g.to(1_400);
        }
        r.ask();
        if f > mean { most = most.max(r.p.stats().free_bytes + r.dead); }
    }
    if half {   // The flight ends in a quiet place: nothing new until half of the textures are gone.
        let n = r.die.len();
        while r.die.len() > n / 2 { r.frame(); r.ask(); }
    }
    let s = r.p.stats();
    assert!(s.place_bytes == r.live + r.dead);
    // Moving the last textures out of the emptiest heaps until the rest just fits.
    let mut used: Vec<u64> = r.p.heaps().iter().map(|h| h.1).filter(|&u| u > 0).collect();
    used.sort();
    let need = used.iter().sum::<u64>().div_ceil(heap_mib << 20) as usize;
    let moved: u64 = used[..used.len() - need].iter().sum();
    let saved = (used.len() - need) as f64 * heap_mib as f64;
    let m = |b: u64| b as f64 / MIB;
    println!("{:5} {:>4} {:>5} {:>5} | {:6} {:6.0} {:6.0} | {:6.0} {:5.0} {:5.0} {:6.0} | {:6.0} | {:5} {:5} {:5} | {:5.1} {:6.0} | {:6.0} {:6.0}",
        format!("{life:?}"), heap_mib, if by_size { "size" } else { "one" }, if half { "half" } else { "full" },
        r.die.len(), m(s.heap_bytes), m(r.live), m(s.free_bytes - s.empty_bytes), m(s.empty_bytes), m(r.dead), m(s.free_bytes + r.dead), m(most),
        s.made, s.made_late, s.returned, r.ns as f64 / r.takes as f64 / 1e3, r.slowest as f64 / 1e3, m(moved), saved);
}

fn main() {
    println!("MiB; dead: nobody uses them, not given back yet; total: free in heaps + dead, the limit is 1024");
    println!("life  heap group   end |   live  heaps   used |   free spare  dead  total |   most |  made  late  back | us/take  most | move, gives back");
    for life in [Life::Areas, Life::Alone] {
        for half in [false, true] {
            for mib in [64, 32, 16, 8] { flight(life, mib, false, half); }
            flight(life, 16, true, half);
        }
    }
}
