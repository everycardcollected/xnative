//! src/core_rs/texmem/direct.rs against what the GPU did: tools/memory_runs/directfill/run1.txt has, for every shape, a hash of the place of every single
//! block (print_of in tests/unit/test_direct_fill_gpu.m). Usage: direct run1.txt
#![allow(dead_code)]
#[path = "../../src/core_rs/texmem/direct.rs"]
mod direct;
use direct::*;
use std::collections::{HashMap, HashSet};

fn dims(s: &str) -> (u32, u32) { let (w, h) = s.split_once('x').unwrap(); (w.parse().unwrap(), h.parse().unwrap()) }
fn shape(b: u32, px: u32, w: u32, h: u32, mips: u32, slices: u32) -> Shape {
    Shape { block_bytes: b, block_px: px, width: w, height: h, mips, slices, flat: 1, lossless: 0, slice_size: 0 }
}
/// The places in the order of the test's list of levels, and whether each block has a place of its own inside the texture.
fn places(m: &Map) -> (u32, bool) {
    let (mut hash, mut seen, mut ok) = (2166136261u32, HashSet::new(), true);
    for s in 0..m.slices {
        for l in 0..m.mips {
            let v = m.level[l as usize];
            for y in 0..v.h { for x in 0..v.w {
                let at = m.at(l, s, x, y);
                ok &= seen.insert(at) && at + (1 << m.e) <= m.size;
                hash = (hash ^ at as u32).wrapping_mul(16777619);
            } }
        }
    }
    (hash, ok)
}

/// The slice size of a recorded texture was not printed; the one its layout has is taken, so this does not test that guard.
fn with_slices(s: &Shape, size: u64) -> Result<Map, Refuse> {
    if s.slices == 1 { return map(s, size); }
    let stride = size / u64::from(s.slices);
    (0..=128).map(|i| map(&Shape { slice_size: stride - i * 128, ..*s }, size)).find(|m| m.is_ok()).unwrap_or(Err(Refuse::MetalSize))
}

fn main() {
    let text = std::fs::read_to_string(std::env::args().nth(1).expect("run1.txt")).unwrap();
    let (mut bad, mut shapes, mut uneven, mut blocks) = (0, 0, 0, 0u64);
    let mut order = "";
    let mut sizes: HashMap<(u32, u32, u32, u32, u32), (u64, u64)> = HashMap::new(); // -> size, start of level 1
    // An order line belongs to the line below it, and to the shapes with as many bytes a block that say "same as".
    let mut lines = Vec::new();
    for line in text.lines() {
        if let Some(o) = line.trim().strip_prefix("order: L0") { order = o; continue; }
        let of = std::mem::take(&mut order);
        let f: Vec<&str> = line.split_whitespace().collect();
        if f.len() < 9 || f[1] != "placed" || !line.contains("fp=") { continue; }
        let (b, px) = match f[0] { "BC1" | "BC4" => (8, 4), "BC3" | "BC5" | "BC7" => (16, 4), "RGBA8" => (4, 1), "RG32Uint" => (8, 1), "RGBA32Uint" => (16, 1), _ => panic!("{line}") };
        let (w, h) = dims(f[2]);
        let slices: u32 = f[3][1..].parse().unwrap();
        let mips: u32 = f[4][1..].parse().unwrap();
        let fp = u32::from_str_radix(f[7].strip_prefix("fp=").unwrap().trim_end_matches(','), 16).unwrap();
        if !of.is_empty() {
            let hex = |s: &str| u64::from_str_radix(s, 16).unwrap();
            let l1 = of.split(" L1 ").nth(1).map_or(0, |t| hex(t.split('@').nth(1).unwrap().split(|c: char| !c.is_ascii_hexdigit()).next().unwrap()));
            sizes.insert((b, w, h, slices, mips), (hex(of.rsplit("size ").next().unwrap()), l1));
        }
        lines.push((line, b, px, w, h, slices, mips, f[5].parse::<u64>().unwrap(), fp));
    }
    for (line, b, px, w, h, slices, mips, n, fp) in lines {
        // The size Metal gave; not printed for the variants with one mip and the uncompressed twins.
        let size = if px == 1 { None } else { sizes.get(&(b, w, h, slices, mips)).map(|s| s.0)
            .or_else(|| if mips == 1 { sizes.iter().find(|(k, _)| (k.0, k.1, k.2) == (b, w, h)).map(|s| s.1.1) } else { None }) };
        let tried = match size {
            // Of the recorded sizes of one slice there is none: the largest that fits the stride is looked for.
            Some(size) => with_slices(&shape(b, px, w, h, mips, slices), size),
            // Not printed: the size of the square or even shape follows from its number of blocks; each level on 128 bytes.
            None => { let s: u64 = (0..mips).map(|l| (u64::from((w >> l).max(1).div_ceil(px)) * u64::from((h >> l).max(1).div_ceil(px)) * u64::from(b)).next_multiple_of(128)).sum();
                      map(&shape(b, px, w, h, mips, slices), s) }
        };
        let m = match tried { Ok(m) => m, Err(e) => { println!("FAIL refused {e:?}: {line}"); bad += 1; continue; } };
        let (hash, ok) = places(&m);
        if hash != fp || !ok { println!("FAIL places {hash:08x}, own and inside {ok}: {line}"); bad += 1; }
        shapes += 1;
        blocks += n;
        uneven += u32::from((w, h) == (768, 1024) || (w, h) == (1500, 700));
        // Another size than Metal's is refused.
        for other in [m.size - 128, m.size + 128, m.size + TILE] {
            if map(&shape(b, px, w, h, mips, slices), other).is_ok_and(|o| places(&o).0 != hash) { println!("FAIL size {other:x} taken: {line}"); bad += 1; }
        }
    }
    println!("{shapes} recorded shapes ({uneven} with uneven levels), {blocks} blocks");
    if shapes < 120 || uneven < 10 { println!("FAIL too few shapes read"); bad += 1; }

    // What is refused, and with which reason.
    let ok = shape(16, 4, 256, 256, 9, 1);
    let size = 16 * (4096 + 1024 + 256 + 64 + 16) + 128 * 4;
    let say = |s: Shape, n: u64| map(&s, n).err();
    let with = |f: &dyn Fn(&mut Shape)| { let mut s = ok; f(&mut s); s };
    let cases = [
        (say(ok, size), None, "even"),
        (say(ok, size + 128), Some(Refuse::MetalSize), "size"),
        (say(with(&|s| s.flat = 0), size), Some(Refuse::Kind), "kind"),
        (say(with(&|s| s.block_bytes = 2), size), Some(Refuse::Block), "2 bytes"),
        (say(with(&|s| s.block_bytes = 4), size), Some(Refuse::Block), "4 bytes, 4x4"),
        (say(with(&|s| { s.block_px = 1; s.lossless = 1; }), size), Some(Refuse::Lossless), "lossless"),
        (say(with(&|s| s.width = 0), size), Some(Refuse::Size), "width"),
        (say(with(&|s| s.mips = 10), size), Some(Refuse::Size), "mips"),
        (say(with(&|s| s.slices = 0), size), Some(Refuse::Size), "slices"),
        (say(with(&|s| s.width = 32768), size), Some(Refuse::Size), "too wide"),
    ];
    for (got, want, what) in cases { if got != want { println!("FAIL refusal {what}: {got:?}"); bad += 1; } }
    // Fewer levels, the same places and the same size (Metal's own: BC7 256x256 has 0x15700 bytes with 2 to 9 levels, 0x10000 with one).
    for mips in 1..=9 {
        let (all, few) = (map(&ok, size).unwrap(), map(&with(&|s| s.mips = mips), if mips == 1 { 0x10000 } else { 0x15700 }));
        if size != 0x15700 || !few.is_ok_and(|f| f.level[..mips as usize] == all.level[..mips as usize]) { println!("FAIL {mips} levels of 9: {few:?}"); bad += 1; }
    }

    let m = map(&ok, size).unwrap();
    let j = Job { kernel: 4, level: 1, bytes: 65536, param: [27 | 16 << 8 | 6 << 13 | 6 << 18, 1, 0, 0, 0, 16, 0, 32 | 32 << 16, ], ..Job::default() };
    let item = |f: &dyn Fn(&mut Job), at: u64, heap: u64| { let mut k = j; f(&mut k); m.item(&k, at, heap, 0).err() };
    let cases = [
        (item(&|_| {}, 128, 1 << 20), None, "job"),
        (item(&|k| k.to_title = 1, 128, 1 << 20), Some(Refuse::ToGuest), "to guest"),
        (item(&|k| k.src_kind = 1, 128, 1 << 20), Some(Refuse::Source), "source"),
        (item(&|k| k.param[5] |= 8, 128, 1 << 20), Some(Refuse::Volume), "volume"),
        (item(&|k| k.param[5] |= 2, 128, 1 << 20), Some(Refuse::Plane), "plane"),
        (item(&|k| k.param[5] = 0, 128, 1 << 20), Some(Refuse::Job), "not a block format"),
        (item(&|k| k.kernel = 3, 128, 1 << 20), Some(Refuse::Job), "block bytes"),
        (item(&|k| k.level = 9, 128, 1 << 20), Some(Refuse::Job), "level"),
        (item(&|k| k.slice = 1, 128, 1 << 20), Some(Refuse::Job), "slice"),
        (item(&|k| k.param[0] = k.param[0] & !255 | 170, 128, 1 << 20), Some(Refuse::Job), "equation"),
        (item(&|k| k.param[6] = 1, 128, 1 << 20), Some(Refuse::Job), "x"),
        (item(&|k| k.param[6] = 1 << 16, 128, 1 << 20), Some(Refuse::Job), "y"),
        (item(&|k| k.param[7] = 0, 128, 1 << 20), Some(Refuse::Job), "empty"),
        (item(&|_| {}, 64, 1 << 20), Some(Refuse::Place), "place not on 128"),
        (item(&|_| {}, 128, size), Some(Refuse::Place), "over the heap's end"),
        (item(&|_| {}, (1 << 32) - 128, 1 << 40), Some(Refuse::Place), "over 4 GiB"),
        (item(&|_| {}, u64::MAX - 127, u64::MAX), Some(Refuse::Place), "wraps"),
    ];
    for (got, want, what) in cases { if got != want { println!("FAIL item {what}: {got:?}"); bad += 1; } }
    println!("{}", if bad == 0 { "PASS" } else { "FAILED" });
    std::process::exit(i32::from(bad != 0));
}
