//! Random scripts from a seed, and shrinking a failing one.
use crate::contract::*;
use crate::events::*;

pub struct Rng(u64);
impl Rng {
    pub fn new(seed: u64) -> Self { Rng(seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) ^ 0xD1B5_4A32_D192_ED03) }
    pub fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ (z >> 31)
    }
    pub fn below(&mut self, n: u64) -> u64 { self.next() % n }
    pub fn pick<'a, T>(&mut self, v: &'a [T]) -> &'a T { &v[self.below(v.len() as u64) as usize] }
}

const BASE: u64 = 0x6_0000_0000;
const VPAGES: u64 = 10;
const PPAGES: u64 = 14;
const SLOTS: u64 = 7;

/// The textures of one seed: a few addresses, each with one or two formats.
fn textures(r: &mut Rng) -> Vec<View> {
    let mut out = Vec::new();
    let crowd = BASE + r.below(VPAGES) * PAGE;
    for _ in 0..3 + r.below(4) {
        let (va, mips) = match r.below(4) {
            // Small ones in the same page, often in the same 16 KiB part; a write may hit only one of them.
            0 | 1 => {
                let b = *r.pick(&[0x1000u64, 0x1000, 0x4000, 0x8000]);
                let near = if r.below(2) == 0 { PART.max(b) } else { PAGE };
                (crowd + r.below(near / b) * b, vec![(0, b / 2), (b / 2, b / 4), (b / 2 + b / 4, b / 4)])
            }
            // Whole pages, the small mips sharing the last one.
            2 => {
                let n = 1 + r.below(3);
                (BASE + r.below(VPAGES - n) * PAGE, vec![(0, n * PAGE), (n * PAGE, PAGE / 2), (n * PAGE + PAGE / 2, PAGE / 4)])
            }
            _ => {
                let n = 1 + r.below(2);
                (BASE + r.below(VPAGES - 2 * n) * PAGE, vec![(0, n * PAGE), (n * PAGE, n * PAGE)])
            }
        };
        let count = mips.len() as u32;
        let format = 1 + r.below(4) as u32;
        out.push(View { va, format, mips: mips.clone(), first: 0, count });
        if r.below(2) == 0 { out.push(View { va, format: format + 5, mips, first: 0, count }); }
    }
    out
}
/// An address and the pages to map there. Runs, holes and repeats all occur; pages are few, so old ones return.
fn mapping(r: &mut Rng) -> (u64, Vec<Option<Page>>) {
    let at = r.below(VPAGES);
    let n = 1 + r.below(3.min(VPAGES - at));
    let gone = r.below(4) == 0;
    let p = r.below(PPAGES);
    let pages = (0..n).map(|i| (!gone && r.below(6) != 0).then_some(((p + i) % PPAGES) as Page)).collect();
    (BASE + at * PAGE, pages)
}
/// A descriptor of one of the textures, for some of its mips.
fn view(r: &mut Rng, tex: &[View]) -> View {
    let mut v = r.pick(tex).clone();
    v.first = r.below(v.mips.len() as u64) as u32;
    v.count = 1 + r.below(v.mips.len() as u64 - u64::from(v.first)) as u32;
    v
}
/// The memory of one mip of a texture, or a part of it.
fn range(r: &mut Rng, tex: &[View]) -> (u64, u64) {
    let v = r.pick(tex);
    let k = v.key(r.below(v.mips.len() as u64) as u32);
    let n = k.2 / CELL;
    let lo = if r.below(2) == 0 { 0 } else { r.below(n) };
    let m = if r.below(2) == 0 { n - lo } else { 1 + r.below(n - lo) };
    (k.0 + lo * CELL, m * CELL)
}
fn slot(r: &mut Rng) -> Slot { r.below(SLOTS) as Slot }

/// `rw`: textures are also written by the GPU.
pub fn script(seed: u64, len: usize, rw: bool) -> Vec<Ev> {
    let r = &mut Rng::new(seed);
    let tex = textures(r);
    let mut val = 0u32;
    let mut made: Vec<View> = Vec::new();   // only words of a view that was created can come back
    let mut out = Vec::with_capacity(len + 1);
    out.push(Ev::Map { va: BASE, pages: (0..VPAGES).map(|_| Some(r.below(PPAGES) as Page)).collect() });
    while out.len() < len {
        val += 1;
        out.push(match r.below(100) {
            0..12 => { let (va, pages) = mapping(r); Ev::Map { va, pages } }
            12..30 => { let (va, bytes) = range(r, &tex); Ev::Write { va, bytes, val } }
            30..33 => { let (va, bytes) = range(r, &tex); Ev::Read { va, bytes } }
            33..43 => { let view = view(r, &tex); made.push(view.clone()); Ev::Desc { slot: slot(r), view } }
            43..46 => Ev::Copy { dst: slot(r), src: slot(r) },
            46..49 => Ev::Memcpy { dst: slot(r), src: slot(r) },
            49..52 if !made.is_empty() => Ev::Words { dst: slot(r), view: r.pick(&made).clone() },
            49..57 => Ev::Clear { slot: slot(r) },
            57..78 => {
                let mut ops = Vec::new();
                for _ in 0..1 + r.below(4) {
                    val += 1;
                    ops.push(match r.below(if rw { 14 } else { 10 }) {
                        0 => { let (va, pages) = mapping(r); GpuOp::Map { va, pages } }
                        1 | 2 => { let (va, bytes) = range(r, &tex); GpuOp::WriteRaw { va, bytes, val } }
                        3 => { let (va, bytes) = range(r, &tex); GpuOp::ReadRaw { va, bytes } }
                        10 | 11 => GpuOp::Store { slot: slot(r), mip: r.below(3) as u32, val },
                        12 | 13 => {
                            let view = r.pick(&tex).clone();
                            let mip = r.below(view.mips.len() as u64) as u32;
                            GpuOp::Target { view, mip, val }
                        }
                        _ => GpuOp::Sample { slot: slot(r), mip: r.below(3) as u32 },
                    });
                }
                Ev::Submit { ops }
            }
            78..90 => Ev::End,
            _ => Ev::Advance,
        });
    }
    out
}

/// What kind of error it is: the word after the frame number.
pub fn kind(e: &str) -> &str { e.split(": ").nth(1).unwrap_or(e) }

/// Drop events, then ops, while the script still fails in the same way.
pub fn shrink(evs: &[Ev], fails: &dyn Fn(&[Ev]) -> bool) -> Vec<Ev> {
    let mut cur = evs.to_vec();
    loop {
        let before = (cur.len(), ops(&cur));
        let mut n = cur.len().div_ceil(2);
        while n > 0 {
            let mut i = 0;
            while i < cur.len() {
                let mut t = cur.clone();
                t.drain(i..(i + n).min(cur.len()));
                if fails(&t) { cur = t; } else { i += n; }
            }
            n /= 2;
        }
        for i in 0..cur.len() {
            let mut k = 0;
            while let Ev::Submit { ops } = &cur[i] {
                if ops.len() < 2 || k >= ops.len() { break; }
                let mut t = cur.clone();
                if let Ev::Submit { ops } = &mut t[i] { ops.remove(k); }
                if fails(&t) { cur = t; } else { k += 1; }
            }
        }
        if (cur.len(), ops(&cur)) == before { return cur; }
    }
}
fn ops(e: &[Ev]) -> usize { e.iter().map(|e| if let Ev::Submit { ops } = e { ops.len() } else { 0 }).sum() }
