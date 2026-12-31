// Tests of the exact BC upload rectangles (`bc_exact_map_of`, `BcExactMap::piece_rect`, `bc_exact_pieces` in tex_jobs.rs)
// and of CONV_WIDEN_BLOCK.
// (1) Over the real rows of tex_equations.inc, for every proven mode and piece size, both BC element sizes, 8 slices and every
// combination of the coordinate bits outside the block: the elements whose address lies in a piece are exactly its rectangle.
// (2) A CPU simulation of tex_convert_batch (preserve, convert, blit): the exact jobs leave every element as the original jobs
// do, over aligned and random ranges, clipped levels, mips and slices.
// (3) `Coherence`: exact pieces switched off, the counters, and the rules of CONV_WIDEN_BLOCK.
use super::coherence::*;
use super::tex_jobs::*;

const KB16: u64 = 16 << 10;
const KB64: u64 = 64 << 10;

/// The layout block log2 that tex_layout.c gives a swizzle mode (blocks[]).
fn mode_log2(mode: u32) -> u32 { if mode == 31 { 19 } else { 16 } }

fn dims(e: u32, log2: u32) -> (u32, u32) {
    // tex_layout.c plane(): no samples: rest = log2 - e, bw = (rest + 1) / 2, bh = rest - bw.
    let rest = log2 - e;
    let bw = (rest + 1) / 2;
    (bw, rest - bw)
}

fn bc_plane_l(mode: u32, e: u32, log2: u32) -> CohTexPlane {
    let (bw, bh) = dims(e, log2);
    let mut p = CohTexPlane::default();
    p.eq = tex_eq_index(mode, 0, 0, e).expect("equation row");
    p.e = e;
    p.log2 = log2;
    p.bw = bw;
    p.bh = bh;
    p.block = 4;
    p
}

fn bc_plane(mode: u32, e: u32) -> CohTexPlane { bc_plane_l(mode, e, mode_log2(mode)) }

/// A consistent synthetic BC layout (no mip tail): level k is max(w >> k, 1) x max(h >> k, 1) elements, its own pitch
/// of layout blocks, levels one after another in a slab, one slab per array slice.
fn bc_all_l(mode: u32, e: u32, log2: u32, w: u32, h: u32, levels: u32, slices: u32) -> CohTexAll {
    let mut p = bc_plane_l(mode, e, log2);
    let mut at = 0u64;
    for k in 0..levels as usize {
        let (lw, lh) = ((w >> k).max(1), (h >> k).max(1));
        let pitch = lw.div_ceil(1 << p.bw);
        let rows = lh.div_ceil(1 << p.bh);
        let bytes = u64::from(pitch) * u64::from(rows) << log2;
        p.level[k] = CohTexLevel { base: at, bytes, pitch, tx: 0, ty: 0, w: lw, h: lh, d: slices, row: 0, in_tail: 0, tail_bytes: 0 };
        at += bytes;
    }
    p.slab = at;
    p.slabs = slices;
    p.bytes = at * u64::from(slices);
    p.levels = levels;
    p.tail = levels;
    CohTexAll { plane: [p, CohTexPlane::default()], planes: 1, mode, d3: 0, nmeta: 0, bytes: p.bytes, align: 65536,
                meta_at: [0, 0], meta_bytes: [0, 0] }
}

fn bc_all(mode: u32, e: u32, w: u32, h: u32, levels: u32, slices: u32) -> CohTexAll {
    bc_all_l(mode, e, mode_log2(mode), w, h, levels, slices)
}

/// The proven piece sizes (log2 bytes) per mode.
fn expected_sizes(mode: u32, e: u32) -> Vec<u32> {
    match (mode, e) { (31, 3) => vec![16, 17, 18], (31, 4) => vec![17, 18], _ => vec![14, 15] }
}

/// For every element of block (c, r) at `slice`: (address, x, y) with the block bijection asserted.
fn block_addrs(p: &CohTexPlane, c: u32, r: u32, slice: u32) -> Vec<(u32, u32, u32)> {
    let (bwid, bhgt) = (1u32 << p.bw, 1u32 << p.bh);
    let mut seen = vec![false; 1usize << (p.log2 - p.e)];
    let mut out = Vec::with_capacity((bwid * bhgt) as usize);
    for y in 0..bhgt {
        for x in 0..bwid {
            let a = tex_in_block(p, c * bwid + x, r * bhgt + y, slice);
            assert!(a < (1 << p.log2) && a % (1 << p.e) == 0, "in-block, element-aligned");
            assert!(!std::mem::replace(&mut seen[(a >> p.e) as usize], true), "bijection");
            out.push((a, x, y));
        }
    }
    out
}

#[test]
fn exact_piece_sets_are_rects_exhaustive() {
    let mut checked = 0u64;
    for mode in BC_EXACT_MODES {
        for e in [3u32, 4] {
            let p = bc_plane(mode, e);
            let m = bc_exact_map_of(p.eq, e, p.log2, p.bw, p.bh).unwrap_or_else(|| panic!("mode {mode} e {e}: no proof"));
            let sizes: Vec<u32> = (14..p.log2).filter(|&j| m.has_size(j)).collect();
            assert_eq!(sizes, expected_sizes(mode, e), "mode {mode} e {e}: proven piece sizes");
            assert_eq!(m.min_log2, sizes[0]);
            // Every out-of-block x / y bit that in_block and the kernel read (x below 9 / 12, y below 9 / 11), 8 slices.
            let (nx, ny) = if p.log2 > 16 { (12u32, 11u32) } else { (9, 9) };
            let (ncx, ncy) = (1u32 << (nx - p.bw), 1u32 << (ny - p.bh));
            for slice in 0..8u32 {
                for c in 0..ncx {
                    for r in 0..ncy {
                        let addrs = block_addrs(&p, c, r, slice);
                        for &j in &sizes {
                            let npieces = 1usize << (p.log2 - j);
                            let rects: Vec<_> = (0..npieces as u64).map(|i| m.piece_rect(i << j, j, c, r).expect("rect")).collect();
                            let mut cnt = vec![0u64; npieces];
                            for &(a, x, y) in &addrs {
                                let pi = (a >> j) as usize;
                                let (x0, y0, x1, y1) = rects[pi];
                                assert!(x >= x0 && x < x1 && y >= y0 && y < y1,
                                        "mode {mode} e {e} slice {slice} block ({c},{r}) elem ({x},{y}) addr {a:#x} piece {j}/{pi}");
                                cnt[pi] += 1;
                            }
                            // Each rect lies in the block and holds exactly the piece's element count: rect == piece set.
                            for (pi, &(x0, y0, x1, y1)) in rects.iter().enumerate() {
                                assert!(x1 <= 1 << p.bw && y1 <= 1 << p.bh);
                                assert_eq!(u64::from((x1 - x0) * (y1 - y0)), 1u64 << (j - e), "rect area = piece elements");
                                assert_eq!(cnt[pi], 1u64 << (j - e));
                            }
                        }
                        checked += addrs.len() as u64;
                    }
                }
            }
        }
    }
    eprintln!("exact piece address sets: {checked} elements checked against every proven piece size");
}

/// Negative control: in mode 31 the coordinates outside the block matter. Rectangles computed for block (0, 0) and used
/// at block (1, 0) or (0, 1) put elements outside their piece.
#[test]
fn block_xor_neg_control() {
    for e in [3u32, 4] {
        let p = bc_plane(31, e);
        let m = bc_exact_map_of(p.eq, e, p.log2, p.bw, p.bh).unwrap();
        for (c, r) in [(1u32, 0u32), (0, 1)] {
            assert_ne!(m.block_xor(c, r) & (0x7 << 16), 0, "e {e} block ({c},{r}) flips a piece bit");
            let j = m.min_log2;
            let mut wrong = 0u64;
            for (a, x, y) in block_addrs(&p, c, r, 0) {
                let (x0, y0, x1, y1) = m.piece_rect(u64::from(a >> j) << j, j, 0, 0).unwrap();   // XOR of (0, 0) = none
                if !(x >= x0 && x < x1 && y >= y0 && y < y1) { wrong += 1; }
            }
            assert!(wrong > 0, "NEG: omitting block_xor at ({c},{r}) e {e} must misplace elements");
        }
    }
}

#[test]
fn mode27_and_others_refused() {
    // Mode 27: a quarter's elements are not a rectangle (its bounding box is larger), so the proof refuses it.
    for e in [3u32, 4] {
        let p = bc_plane(27, e);
        assert!(bc_exact_map_of(p.eq, e, p.log2, p.bw, p.bh).is_none_or(|m| !m.has_size(14)), "mode 27 e {e} must not be provable");
        let (bwid, bhgt) = (1u32 << p.bw, 1u32 << p.bh);
        let (mut x0, mut y0, mut x1, mut y1, mut n) = (u32::MAX, u32::MAX, 0u32, 0u32, 0u32);
        for y in 0..bhgt {
            for x in 0..bwid {
                if u64::from(tex_in_block(&p, x, y, 0)) < KB16 {
                    x0 = x0.min(x); y0 = y0.min(y); x1 = x1.max(x + 1); y1 = y1.max(y + 1); n += 1;
                }
            }
        }
        assert!((x1 - x0) * (y1 - y0) > n, "mode 27 e {e}: quarter 0 is not one rectangle");
        // And the emitter never cuts it.
        let all = bc_all(27, e, 256, 128, 1, 1);
        assert!(all.bc_exact_map(0, 0).is_none());
    }
    // A wrong block size for the row (bw + bh + e != log2) or a log2 the kernel reads differently: refused.
    let p = bc_plane(31, 3);
    assert!(bc_exact_map_of(p.eq, 3, 16, p.bw, p.bh).is_none());
    assert!(bc_exact_map_of(p.eq, 3, 19, p.bw, p.bh - 1).is_none());
    // Mode 31 with a 64 KiB block in the plane, which tex_layout.c never gives: refused.
    let mut a = bc_all(31, 3, 256, 256, 1, 1);
    a.plane[0].log2 = 16;
    assert!(a.bc_exact_map(0, 0).is_none());
    // Modes outside BC_EXACT_MODES are never cut, even if a proof existed.
    for mode in [1u32, 2, 5, 6, 21, 22, 24, 27, 28] {
        for e in [3u32, 4] {
            if tex_eq_index(mode, 0, 0, e).is_none() { continue; }
            let all = bc_all(mode, e, 256, 128, 1, 1);
            if all.plane[0].log2 != 16 { continue; }
            assert!(all.bc_exact_map(0, 0).is_none(), "mode {mode} e {e} is not a proven family");
        }
    }
    // Non-BC (block 1), 3D, multi-plane, tails: refused.
    let mut a = bc_all(9, 3, 256, 128, 1, 1);
    a.plane[0].block = 1;
    assert!(a.bc_exact_map(0, 0).is_none());
    let mut a = bc_all(9, 3, 256, 128, 1, 1);
    a.d3 = 1;
    assert!(a.bc_exact_map(0, 0).is_none());
    let mut a = bc_all(9, 3, 256, 128, 1, 1);
    a.plane[0].tail = 0;
    assert!(a.bc_exact_map(0, 0).is_none());
    let mut a = bc_all(9, 3, 256, 128, 1, 1);
    a.planes = 2;
    assert!(a.bc_exact_map(0, 0).is_none());
}

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
}

/// Element images per (slice, level), `w * h << e` bytes, seeded with distinctive sentinels.
fn images(all: &CohTexAll, seed: u64) -> Vec<Vec<u8>> {
    let p = &all.plane[0];
    let mut out = Vec::new();
    for z in 0..p.slabs {
        for k in 0..p.levels as usize {
            let v = &p.level[k];
            let n = ((v.w * v.h) as usize) << p.e;
            out.push((0..n).map(|i| ((i as u64 * 2654435761 + seed + u64::from(z) * 977 + k as u64 * 131) >> 3) as u8 | 0x81).collect());
        }
    }
    out
}

/// tex_convert_batch (element by element), exec's preserve (whole 0) and the final blit, clipped to the level like the
/// Region. Scratch starts as 0xA5, so a whole job that left a live element unwritten would show it.
fn simulate(all: &CohTexAll, va: u64, guest: &[u8], img: &mut [Vec<u8>], jobs: &[CohConvertJob]) {
    let p = &all.plane[0];
    for j in jobs {
        assert_eq!(j.to_title, 0);
        let k = j.level as usize;
        let z = u32::from(j.slice);
        let v = &p.level[k];
        let eb = 1usize << j.kernel;
        let (x0, y0) = (j.param[6] & 0xffff, j.param[6] >> 16);
        let (w, h) = (j.param[7] & 0xffff, j.param[7] >> 16);
        let whole = j.param[5] & 1 != 0;
        let im = &mut img[(z * p.levels) as usize + k];
        let mut scratch = vec![0xa5u8; (w * h) as usize * eb];
        let live = |gx: u32, gy: u32| x0 + gx < v.w && y0 + gy < v.h;
        let ti = |gx: u32, gy: u32| (((y0 + gy) * v.w + x0 + gx) as usize) * eb;
        let si = |gx: u32, gy: u32| ((gy * w + gx) as usize) * eb;
        if !whole {
            for gy in 0..h { for gx in 0..w { if live(gx, gy) { scratch[si(gx, gy)..si(gx, gy) + eb].copy_from_slice(&im[ti(gx, gy)..ti(gx, gy) + eb]); } } }
        }
        let base = u64::from(j.param[3]) | (u64::from(j.param[4]) << 32);
        let (bw, bh, log2) = ((j.param[0] >> 13) & 31, (j.param[0] >> 18) & 15, (j.param[0] >> 8) & 31);
        for gy in 0..h {
            for gx in 0..w {
                let (x, y) = (gx + x0 + (j.param[2] & 0xffff), gy + y0 + (j.param[2] >> 16));
                let at = base.wrapping_add(((u64::from(y >> bh) * u64::from(j.param[1]) + u64::from(x >> bw)) << log2)
                    + u64::from(tex_in_block(p, x, y, z)));
                if at >= j.bytes { continue; }
                let src = (j.va - va + at) as usize;
                scratch[si(gx, gy)..si(gx, gy) + eb].copy_from_slice(&guest[src..src + eb]);
            }
        }
        for gy in 0..h { for gx in 0..w { if live(gx, gy) { im[ti(gx, gy)..ti(gx, gy) + eb].copy_from_slice(&scratch[si(gx, gy)..si(gx, gy) + eb]); } } }
    }
}

/// Checks the structure of one range's exact jobs against its original jobs (one per (level, slice) piece).
fn check_structure(all: &CohTexAll, va: u64, orig: &[CohConvertJob], exact: &[CohConvertJob]) {
    let p = &all.plane[0];
    for o in orig {
        let pcs: Vec<&CohConvertJob> = exact.iter().filter(|j| j.level == o.level && j.slice == o.slice
            && j.va >= o.va && j.va + j.bytes <= o.va + o.bytes).collect();
        if o.param[5] & 1 != 0 {
            assert_eq!(pcs.len(), 1);
            assert_eq!(*pcs[0], *o, "whole jobs are untouched");
            continue;
        }
        if pcs.len() == 1 && *pcs[0] == *o { continue; }   // refused: the original job
        // The pieces tile the original bytes in order; a gap (a dropped piece) holds no live element.
        let v = &p.level[o.level as usize];
        let obase = o.va.wrapping_add(u64::from(o.param[3]) | u64::from(o.param[4]) << 32);   // the level's start va
        let gap_dead = |lo: u64, hi: u64| {
            for y in 0..v.h {
                for x in 0..v.w {
                    let a = obase + ((u64::from(y >> p.bh) * u64::from(v.pitch) + u64::from(x >> p.bw)) << p.log2)
                        + u64::from(tex_in_block(p, x, y, u32::from(o.slice)));
                    assert!(!(a >= lo && a < hi), "a dropped piece [{lo:#x}, {hi:#x}) holds live element ({x},{y})");
                }
            }
        };
        let mut at = o.va;
        for j in &pcs {
            assert!(j.va >= at, "pieces in order, disjoint");
            if j.va > at { gap_dead(at, j.va); }
            at = j.va + j.bytes;
            assert_eq!(j.param[5] & (1 | CONV_P5_LBLOCK), 1 | CONV_P5_LBLOCK, "whole + exact-piece bit");
            assert_eq!(j.param[5] & !(1 | CONV_P5_LBLOCK | CONV_P5_LROW), o.param[5] & !1, "plane / d3 / block bits kept");
            assert_eq!((j.param[0], j.param[1], j.param[2], j.kernel, j.texture), (o.param[0], o.param[1], o.param[2], o.kernel, o.texture));
            assert_eq!(j.va.wrapping_add(u64::from(j.param[3]) | u64::from(j.param[4]) << 32),
                       o.va.wrapping_add(u64::from(o.param[3]) | u64::from(o.param[4]) << 32), "same level origin");
        }
        if at < o.va + o.bytes { gap_dead(at, o.va + o.bytes); }
        // Every live element of each piece's rect maps inside the piece's bytes (whole is sound) ...
        for j in &pcs {
            let (x0, y0, w, h) = (j.param[6] & 0xffff, j.param[6] >> 16, j.param[7] & 0xffff, j.param[7] >> 16);
            assert!(w > 0 && h > 0 && x0 + w <= v.w && y0 + h <= v.h, "clipped, non-empty");
            let base = u64::from(j.param[3]) | (u64::from(j.param[4]) << 32);
            for y in y0..y0 + h {
                for x in x0..x0 + w {
                    let at = base.wrapping_add(((u64::from(y >> p.bh) * u64::from(v.pitch) + u64::from(x >> p.bw)) << p.log2)
                        + u64::from(tex_in_block(p, x, y, u32::from(j.slice))));
                    assert!(at < j.bytes, "live element of an exact rect outside its bytes");
                }
            }
        }
        // ... the rects are disjoint, and their enclosing layout blocks (execUploadSparseRect) are the original rect.
        for (a, b) in pcs.iter().enumerate().flat_map(|(i, a)| pcs[i + 1..].iter().map(move |b| (a, b))) {
            let r = |j: &CohConvertJob| (j.param[6] & 0xffff, j.param[6] >> 16, (j.param[6] & 0xffff) + (j.param[7] & 0xffff), (j.param[6] >> 16) + (j.param[7] >> 16));
            let (ra, rb) = (r(a), r(b));
            assert!(ra.2 <= rb.0 || rb.2 <= ra.0 || ra.3 <= rb.1 || rb.3 <= ra.1, "disjoint rects");
        }
        // The union of the pieces' sparse rectangles, as a set of layout block cells, is that of the original job, not
        // only its bounding box.
        assert_eq!(sparse_cells(p, v, &pcs.iter().map(|j| **j).collect::<Vec<_>>()), sparse_cells(p, v, &[*o]),
                   "sparse residency cells = the original rect's");
    }
    let _ = va;
}

/// The layout block cells (column, row) that jobs' sparse rectangles cover, as execUploadSparseRect in exec_upload.h does
/// in element units: LBLOCK the enclosing layout blocks, LBLOCK + LROW the whole block row (`pitch` blocks), else the
/// rectangle itself; clipped to the level.
fn sparse_cells(p: &CohTexPlane, v: &CohTexLevel, jobs: &[CohConvertJob]) -> Vec<(u32, u32)> {
    let mut cells = std::collections::BTreeSet::new();
    for j in jobs {
        let (mut x0, mut y0) = (j.param[6] & 0xffff, j.param[6] >> 16);
        let (mut x1, mut y1) = (x0 + (j.param[7] & 0xffff), y0 + (j.param[7] >> 16));
        if j.param[5] & CONV_P5_LBLOCK != 0 {
            x0 = x0 >> p.bw << p.bw; y0 = y0 >> p.bh << p.bh;
            x1 = x1.div_ceil(1 << p.bw) << p.bw; y1 = y1.div_ceil(1 << p.bh) << p.bh;
            if j.param[5] & CONV_P5_LROW != 0 { x0 = 0; x1 = x1.max(j.param[1] << p.bw); }
        }
        let (x1, y1) = (x1.min(v.w), y1.min(v.h));
        for y in (y0..y1).step_by(1 << p.bh) {
            for x in (x0..x1).step_by(1 << p.bw) { cells.insert((x >> p.bw, y >> p.bh)); }
        }
    }
    cells.into_iter().collect()
}

fn emit(all: &CohTexAll, va: u64, lo: u64, hi: u64, exact: bool, st: &mut [u64; BCX_NSTATS]) -> Vec<CohConvertJob> {
    emit_m(all, va, lo, hi, exact, true, st)
}

/// `emit` with the multi-row pieces on or off.
fn emit_m(all: &CohTexAll, va: u64, lo: u64, hi: u64, exact: bool, mrow: bool, st: &mut [u64; BCX_NSTATS]) -> Vec<CohConvertJob> {
    let mut out = Vec::new();
    all.emit_jobs_ex(va, 77, 0, lo, hi, false, exact.then_some(st), mrow, &mut out);
    out
}

/// `emit_m` with its own `mrow_min_per_job` (0 = only the geometry of `bc_mrow_pieces`, for small shapes).
fn emit_m_min(all: &CohTexAll, va: u64, lo: u64, hi: u64, exact: bool, mrow: bool, mrow_min: u64, st: &mut [u64; BCX_NSTATS]) -> Vec<CohConvertJob> {
    let mut out = Vec::new();
    all.emit_jobs_ex_with_mrow_min(va, 77, 0, lo, hi, false, exact.then_some(st), mrow, mrow_min, &mut out);
    out
}

#[test]
fn exact_jobs_byte_identical_simulation() {
    let va = 0x7_0000_0000u64;
    let shapes: [(u32, u32, u32, u32); 6] = [(256, 128, 1, 1), (200, 100, 3, 2), (128, 64, 1, 3), (96, 40, 2, 1), (300, 70, 2, 1), (64, 200, 2, 2)];
    let mut rng = Rng(0x9e3779b97f4a7c15);
    let (mut ranges, mut cropped, mut stats) = (0u64, 0u64, [0u64; BCX_NSTATS]);
    for mode in BC_EXACT_MODES.iter().copied().chain([27u32]) {
        for e in [3u32, 4] {
            for &(w, h, levels, slices) in &shapes {
                let all = bc_all(mode, e, w, h, levels, slices);
                let guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
                let mut cases: Vec<(u64, u64)> = Vec::new();
                // Every 16 KiB-aligned range of up to 8 quarters starting in the first 12 quarters of each slab ...
                for s in 0..u64::from(slices) {
                    let slab = s * all.plane[0].slab;
                    for a in 0..12u64 {
                        for n in 1..=8u64 {
                            let (lo, hi) = (slab + a * KB16, slab + (a + n) * KB16);
                            if hi <= all.bytes { cases.push((lo, hi)); }
                        }
                    }
                }
                // ... and random ranges (aligned and unaligned, crossing levels and slabs).
                for _ in 0..40 {
                    let lo = rng.next() % all.bytes;
                    let len = 1 + rng.next() % (160 << 10);
                    let (lo, hi) = if rng.next() & 1 == 0 { (lo & !(KB16 - 1), ((lo + len).div_ceil(KB16) * KB16).min(all.bytes)) } else { (lo, (lo + len).min(all.bytes)) };
                    if lo < hi { cases.push((lo, hi)); }
                }
                for (lo, hi) in cases {
                    let mut none = [0u64; BCX_NSTATS];
                    let orig = emit(&all, va, lo, hi, false, &mut none);
                    let ex = emit(&all, va, lo, hi, true, &mut stats);
                    assert_eq!(none, [0; BCX_NSTATS]);
                    if mode == 27 {
                        // Mode 27 is not cut inside a block. Multi-row pieces off: untouched; on: whole blocks only.
                        let mut s0 = [0u64; BCX_NSTATS];
                        assert_eq!(orig, emit_m(&all, va, lo, hi, true, false, &mut s0), "mode 27 untouched");
                        assert!(ex.iter().all(|j| j.param[5] & CONV_P5_LBLOCK == 0 || j.bytes % KB64 == 0), "mode 27: whole blocks");
                    }
                    if ex != orig { cropped += 1; }
                    check_structure(&all, va, &orig, &ex);
                    let mut a = images(&all, lo);
                    let mut b = images(&all, lo);
                    simulate(&all, va, &guest, &mut a, &orig);
                    simulate(&all, va, &guest, &mut b, &ex);
                    assert!(a == b, "mode {mode} e {e} {w}x{h}x{levels}x{slices} [{lo:#x}, {hi:#x}): bytes differ");
                    ranges += 1;
                }
            }
        }
    }
    assert!(cropped > 1000 && stats[BCX_EXACT_16K] > 0 && stats[BCX_EXACT_32K] > 0 && stats[BCX_MODE27_PARTIAL] > 0);
    eprintln!("simulation: {ranges} ranges, {cropped} cropped, 16k={} 32k={} pieces={} saved_jobs={} refused={} partial_still={} mode27={}",
              stats[BCX_EXACT_16K], stats[BCX_EXACT_32K], stats[BCX_EXACT_PIECES], stats[BCX_PRESERVE_SAVED_JOBS],
              stats[BCX_REFUSED], stats[BCX_PARTIAL_STILL], stats[BCX_MODE27_PARTIAL]);
}

/// Negative control: the simulation catches a cut without a proof (a mode 27 quarter cut as if it were mode 9).
#[test]
fn simulation_neg_control_catches_unproven_crop() {
    let va = 0x7_0000_0000u64;
    let all27 = bc_all(27, 3, 256, 128, 1, 1);
    let all9 = bc_all(9, 3, 256, 128, 1, 1);
    let mut rng = Rng(7);
    let guest: Vec<u8> = (0..all27.bytes).map(|_| rng.next() as u8).collect();
    let mut st = [0u64; BCX_NSTATS];
    let orig = emit(&all27, va, KB16, 2 * KB16, false, &mut st);
    // The mode 9 geometry's pieces with mode 27's equation.
    let mut bad = emit(&all9, va, KB16, 2 * KB16, true, &mut st);
    assert_eq!(bad.len(), 1);
    bad[0].param[0] = orig[0].param[0];
    let mut a = images(&all27, 1);
    let mut b = images(&all27, 1);
    simulate(&all27, va, &guest, &mut a, &orig);
    simulate(&all27, va, &guest, &mut b, &bad);
    assert!(a != b, "NEG: an unproven crop must change bytes");
}

/// Concrete shapes: a 64x32 (BC8) / 32x32 (BC16) quarter, the halves, and a head / run / tail split.
#[test]
fn exact_piece_shapes() {
    let va = 0x7_0000_0000u64;
    let mut st = [0u64; BCX_NSTATS];
    for (e, qw, qh) in [(3u32, 64u32, 32u32), (4, 32, 32)] {
        let all = bc_all(9, e, 512 >> (e - 3), 128, 1, 1);   // 4 blocks per row, 2 rows
        for q in 0..4u64 {
            let j = emit(&all, va, q * KB16, (q + 1) * KB16, true, &mut st);
            assert_eq!(j.len(), 1);
            assert_eq!(j[0].param[5] & (1 | CONV_P5_LBLOCK), 1 | CONV_P5_LBLOCK);
            assert_eq!((j[0].param[7] & 0xffff, j[0].param[7] >> 16), (qw, qh), "quarter rect");
        }
        let j = emit(&all, va, 2 * KB16, 4 * KB16, true, &mut st);
        assert_eq!(j.len(), 1);
        assert_eq!(u64::from((j[0].param[7] & 0xffff) * (j[0].param[7] >> 16)) << e, 2 * KB16, "half rect");
        // [3/4 of block 0, all of block 1, 1/4 of block 2): quarter + full block + quarter (block 1 whole).
        let j = emit(&all, va, 3 * KB16, 9 * KB16, true, &mut st);
        assert_eq!(j.len(), 3);
        assert_eq!(j[1].bytes, 4 * KB16);
        // [1/4, 1) of block 0: quarter + half.
        let j = emit(&all, va, KB16, 4 * KB16, true, &mut st);
        assert_eq!(j.iter().map(|j| j.bytes).collect::<Vec<_>>(), vec![KB16, 2 * KB16]);
        // Two block rows without multi-row pieces: refused, the original rectangle spans whole rows ...
        let j = emit_m(&all, va, 15 * KB16, 17 * KB16, true, false, &mut st);
        assert_eq!((j.len(), j[0].param[5] & 1), (1, 0));
        // ... with it: block 3's last quarter + block 4's first quarter, both partial-row (LROW) pieces.
        let j = emit(&all, va, 15 * KB16, 17 * KB16, true, &mut st);
        assert_eq!(j.iter().map(|j| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW))).collect::<Vec<_>>(),
                   vec![(KB16, 1 | CONV_P5_LBLOCK | CONV_P5_LROW); 2]);
    }
}

const VA: u64 = 0x6_4000_0000;

fn bc_layout(all: &CohTexAll) -> CohLayout {
    let p = &all.plane[0];
    CohLayout {
        va: VA, bytes: all.bytes, mode: all.mode, planes: 1, nmeta: 0, family: 0, plane0_e: p.e as u8, plane0_block: 4,
        plane_at: [0, 0], plane_bytes: [all.bytes, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width: p.level[0].w * 4, height: p.level[0].h * 4, depth: 1, levels: p.levels, slices: p.slabs, format: 71,
    }
}

/// A read-only storage of `all`, every part mapped and Both, then `set` parts given states.
fn bc_storage(all: CohTexAll, set: &[(usize, usize, PartState)], writable: bool) -> (Coherence, StorId) {
    let mut coh = Coherence::new();
    let npages = all.bytes.div_ceil(MEM_PAGE) as u32;
    let pages: Vec<u32> = (0..npages).map(|k| 3000 + k).collect();
    let (_tid, sid, _) = coh.add(bc_layout(&all), Some(Box::new(all)), 991, 0, writable, &pages).unwrap();
    let _ = coh.current_begin(sid, false);
    let _ = coh.current_finish(sid, PartState::Both, &[]);
    coh.unpin_stor(sid);
    let st = coh.stor_mut(sid).unwrap();
    if st.handle == 0 { st.handle = 991; }
    for sl in st.slots.iter_mut() { for p in 0..4 { sl.state[p] = PartState::Both; } }
    for &(si, p, s) in set { st.slots[si].state[p] = s; }
    (coh, sid)
}

#[test]
fn coherence_config_and_stats() {
    let all = bc_all(9, 3, 512, 128, 1, 1);
    let (mut coh, sid) = bc_storage(all, &[], false);
    let j = coh.emit_jobs_batch(&[(sid, KB16, 2 * KB16)], false);
    assert_eq!((j.len(), j[0].param[5] & (1 | CONV_P5_LBLOCK)), (1, 1 | CONV_P5_LBLOCK), "default on");
    let s = coh.bc_exact_stats();
    assert_eq!((s[BCX_EXACT_16K], s[BCX_PRESERVE_SAVED_JOBS], s[BCX_PRESERVE_SAVED_BYTES], s[BCX_SCRATCH_SAVED_BYTES]),
               (1, 1, 64 << 10, 48 << 10));
    // Writebacks are never cropped and never counted.
    let w = coh.emit_jobs_batch(&[(sid, KB16, 2 * KB16)], true);
    assert_eq!(w[0].param[5] & CONV_P5_LBLOCK, 0);
    assert_eq!(coh.bc_exact_stats(), s);
    // Mode 27: counted as partial.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[], false);
    let j = coh.emit_jobs_batch(&[(sid, KB16, 2 * KB16)], false);
    assert_eq!(j[0].param[5] & 1, 0);
    let s = coh.bc_exact_stats();
    assert_eq!((s[BCX_PARTIAL_STILL], s[BCX_MODE27_PARTIAL], s[BCX_PARTIAL_GUEST_BYTES], s[BCX_PARTIAL_RECT_BYTES]),
               (1, 1, KB16, 64 << 10));
}

#[test]
fn block_widening_rules() {
    let bw = CONV_WIDEN_BLOCK;
    // Mode 27, one dirty quarter (page 0 part 1), the rest of its block Both: one whole job.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    let j = coh.emit_jobs_batch_widen(&[(sid, KB16, 2 * KB16)], bw);
    assert_eq!((j.len(), j[0].param[5] & 1, j[0].bytes), (1, 1, 64 << 10));
    let s = coh.bc_exact_stats();
    assert_eq!((s[BCX_BLOCK_WIDENED], s[BCX_BLOCK_WIDEN_BYTES]), (1, 48 << 10));
    // A non-Both part at the edge: no widening.
    for state in [PartState::Gpu, PartState::Cpu, PartState::Stale, PartState::None] {
        let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu), (0, 3, state)], false);
        let mut r = vec![(sid, KB16, 2 * KB16)];
        coh.widen_upload_ranges(&mut r, bw);
        assert_eq!(r, vec![(sid, KB16, 2 * KB16)], "{state:?} edge");
    }
    // Busy / pending merge parts: no widening.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    coh.stor_mut(sid).unwrap().slots[0].busy = 1 << 2;
    let mut r = vec![(sid, KB16, 2 * KB16)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, KB16, 2 * KB16)], "busy part");
    // Writable texture: never.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], true);
    let mut r = vec![(sid, KB16, 2 * KB16)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, KB16, 2 * KB16)], "writable");
    // Mode with exact pieces: an exact quarter needs nothing.
    let (mut coh, sid) = bc_storage(bc_all(9, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    let mut r = vec![(sid, KB16, 2 * KB16)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, KB16, 2 * KB16)], "already exact");
    // Mode with exact pieces, unaligned (part of a diff merge) with Both around it: grows to the exact quarter.
    let (mut coh, sid) = bc_storage(bc_all(9, 3, 512, 128, 1, 1), &[], false);
    let mut r = vec![(sid, KB16 + 4096, KB16 + 8192)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, KB16, 2 * KB16)], "16 KiB snap");
    let j = coh.emit_jobs_batch(&r, false);
    assert_eq!((j.len(), j[0].param[5] & (1 | CONV_P5_LBLOCK)), (1, 1 | CONV_P5_LBLOCK));
    // A quarter whose rectangle is all padding (level of 20 rows: the lower quarters hold nothing) -> whole block.
    let (mut coh, sid) = bc_storage(bc_all(9, 3, 512, 20, 1, 1), &[(0, 1, PartState::Cpu)], false);
    let j0 = coh.emit_jobs_batch(&[(sid, KB16, 2 * KB16)], false);
    assert_eq!(j0[0].param[5] & 1, 0, "dead quadrant refused by the exact path");
    let j = coh.emit_jobs_batch_widen(&[(sid, KB16, 2 * KB16)], bw);
    assert_eq!((j.len(), j[0].param[5] & 1, j[0].bytes), (1, 1, 64 << 10));
    // Budget: growth by more than CONV_BLOCK_WIDEN_MAX is refused.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[], false);
    let mut r = vec![(sid, (64 << 10) - 4096, (64 << 10) + 4096)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, (64 << 10) - 4096, (64 << 10) + 4096)], "over budget");
    // Two dirty quarters of one block: widening either would overlap the other (refused) unless WIDEN_BOTH joins them.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 0, PartState::Cpu), (0, 2, PartState::Cpu)], false);
    let mut r = vec![(sid, 0, KB16), (sid, 2 * KB16, 3 * KB16)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, 0, KB16), (sid, 2 * KB16, 3 * KB16)], "disjointness kept");
    let mut r = vec![(sid, 0, KB16), (sid, 2 * KB16, 3 * KB16)];
    coh.widen_upload_ranges(&mut r, bw | CONV_WIDEN_BOTH);
    assert_eq!(r, vec![(sid, 0, 64 << 10)], "Both join then block snap");
    // Flags without CONV_WIDEN_BLOCK: unchanged.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    let mut r = vec![(sid, KB16, 2 * KB16)];
    coh.widen_upload_ranges(&mut r, CONV_WIDEN_BOTH | CONV_WIDEN_LEVEL);
    assert_eq!(r, vec![(sid, KB16, 2 * KB16)]);
}

/// Random widening: every widened batch uploads only Both bytes beyond the exact ranges, and gives the same texture as
/// the batch without widening when guest and texture agree outside the dirty ranges.
#[test]
fn block_widening_random_sound() {
    let va = VA;
    let mut rng = Rng(0x51ed);
    let mut widened = 0u64;
    for iter in 0..300u64 {
        let mode = if iter % 3 == 0 { 27 } else { BC_EXACT_MODES[(iter % 6) as usize] };
        let e = 3 + (iter & 1) as u32;
        let all = bc_all(mode, e, 384 >> (e - 3), 150, 2, 1);
        let nparts = all.bytes.div_ceil(KB16) as usize;
        // Random non-Both parts; the dirty ranges are some of those (Cpu), plus unaligned sub-ranges.
        let mut set = Vec::new();
        let mut dirty = Vec::new();
        for part in 0..nparts {
            let r = rng.next() % 10;
            if r < 2 {
                set.push((part / 4, part % 4, PartState::Cpu));
                dirty.push((part as u64 * KB16, ((part as u64 + 1) * KB16).min(all.bytes)));
            } else if r == 2 {
                set.push((part / 4, part % 4, PartState::Gpu));
            }
        }
        let (mut coh, sid) = bc_storage(all, &set, false);
        let ranges: Vec<(StorId, u64, u64)> = dirty.iter().map(|&(l, h)| (sid, l, h)).collect();
        if ranges.is_empty() { continue; }
        let exact = coh.emit_jobs_batch(&ranges, false);
        let before = coh.bc_exact_stats()[BCX_BLOCK_WIDENED];
        let wide = coh.emit_jobs_batch_widen(&ranges, CONV_WIDEN_BLOCK);
        widened += coh.bc_exact_stats()[BCX_BLOCK_WIDENED] - before;
        // Every widened byte is either dirty or Both.
        let st = coh.stor(sid).unwrap();
        for j in &wide {
            let (lo, hi) = (j.va - va, j.va - va + j.bytes);
            let mut a = lo & !(KB16 - 1);
            while a < hi {
                let d = dirty.iter().any(|&(l, h)| l <= a && a < h);
                assert!(d || Coherence::bytes_all_both(st, a.max(lo), (a + KB16).min(hi)), "widened over a non-Both part");
                a += KB16;
            }
        }
        // Same texture when guest and texture agree outside the dirty ranges.
        let all = coh.stor(sid).unwrap().tex_all.as_ref().unwrap().as_ref().clone();
        let mut guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
        let mut a = images(&all, iter);
        // Make the texture equal the guest everywhere (a full upload), then dirty the ranges in the guest.
        let full = { let mut s = [0u64; BCX_NSTATS]; emit(&all, va, 0, all.bytes, false, &mut s) };
        simulate(&all, va, &guest, &mut a, &full);
        for &(l, h) in &dirty { for b in &mut guest[l as usize..h as usize] { *b = b.wrapping_add(0x3b); } }
        let mut b = a.clone();
        simulate(&all, va, &guest, &mut a, &exact);
        simulate(&all, va, &guest, &mut b, &wide);
        assert!(a == b, "iter {iter}: widened batch differs");
    }
    assert!(widened > 20, "widening exercised ({widened})");
    eprintln!("block widening random: {widened} ranges widened, all sound");
}

fn miss_sum(s: &[u64; BCX_NSTATS]) -> (u64, u64) {
    (s[BCX_MISS..BCX_MISS + BCM_N].iter().sum(), s[BCX_MISS_RECT..BCX_MISS_RECT + BCM_N].iter().sum())
}

/// The single reason one partial job of `[lo, hi)` gets, checking the totals agree with BCX_PARTIAL_STILL.
#[track_caller]
fn one_reason(all: &CohTexAll, lo: u64, hi: u64) -> usize {
    let mut st = [0u64; BCX_NSTATS];
    let _ = emit_m(all, VA, lo, hi, true, false, &mut st);   // multi-row pieces off
    assert_eq!(st[BCX_PARTIAL_STILL], 1, "one partial job");
    assert_eq!(miss_sum(&st), (1, st[BCX_PARTIAL_RECT_BYTES]));
    (0..BCM_N).find(|&r| st[BCX_MISS + r] == 1).unwrap()
}

#[test]
fn layout_constants_pinned() {
    // include/xn_ra.h has the same numbers; a _Static_assert in tex_store.c holds the C side to them.
    assert_eq!((BCX_MISS, BCX_MISS_RECT, BCX_BW_RANGES, BCX_BW_OVERLAP), (13, 23, 33, 40));
    assert_eq!((BCX_MODE_CNT, BCX_MODE_RECT, BCX_MODE_BUCKETS), (41, 73, 32));
    assert_eq!((BCX_PARTIAL_VIA_BLOCK_WIDEN, BCX_PARTIAL_VIA_MERGE), (105, 106));
    assert_eq!((BCX_EXACT_64K, BCX_EXACT_128K, BCX_EXACT_256K), (107, 108, 109));
    assert_eq!((BCX_L_CNT, BCX_L_RECT, BCX_L_MROW, BCX_L_CLASSES), (110, 115, 120, 5));
    assert_eq!((BCX_BW_VIA_EXACT, BCX_BW_VIA_BLOCK, BCX_BW_VIA_ROWS), (125, 126, 127));
    assert_eq!((BCX_MROW_JOBS, BCX_MROW_PIECES, BCX_MROW_SAVED_BYTES, BCX_MROW_REFUSED, BCX_NSTATS), (128, 129, 130, 131, 136));
    assert_eq!((CONV_P5_LBLOCK, CONV_P5_LROW), (32, 64));
    assert_eq!((BCX_MISS + BCM_N, BCX_MISS_RECT + BCM_N, BCX_MODE_CNT + BCX_MODE_BUCKETS), (BCX_MISS_RECT, BCX_BW_RANGES, BCX_MODE_RECT));
}

#[test]
fn miss_reason_each() {
    let base = || bc_all(9, 3, 512, 128, 1, 1);   // 128 x 64-element blocks: pitch 4, 2 block rows
    let q = (KB16, 2 * KB16);
    let mut a = base(); a.plane[0].tail = 0;
    assert_eq!(one_reason(&a, q.0, q.1), BCM_TAIL);
    let mut a = base(); a.plane[0].block = 1;
    assert_eq!(one_reason(&a, q.0, q.1), BCM_NON_BC);
    let mut a = base(); a.d3 = 1;
    assert_eq!(one_reason(&a, q.0, q.1), BCM_D3);
    let mut a = base(); a.plane[0].eq = 255;   // TEX_LINEAR
    assert_eq!(one_reason(&a, q.0, q.1), BCM_LINEAR);
    let mut a = base(); a.plane[0].log2 = 12;
    assert_eq!(one_reason(&a, 4096 + 256, 2 * 4096), BCM_LOG2_NE16);
    let a = bc_all(27, 3, 512, 128, 1, 1);
    assert_eq!(one_reason(&a, q.0, q.1), BCM_MODE_OTHER);
    let mut a = base(); a.plane[0].level[0].tx = 1;
    assert_eq!(one_reason(&a, q.0, q.1), BCM_TX_TY);
    assert_eq!(one_reason(&base(), KB16 + 4096, 2 * KB16), BCM_UNALIGNED);
    assert_eq!(one_reason(&base(), 3 * (64 << 10) + 3 * KB16, 4 * (64 << 10) + KB16), BCM_MULTI_ROW);
    // Dead quadrant (level of 20 rows: the y-high quarters hold no live element): eligible shape, refused.
    assert_eq!(one_reason(&bc_all(9, 3, 512, 20, 1, 1), KB16, 2 * KB16), BCM_OTHER);
    // Mode histogram: mode_other jobs by mode, counts and rect bytes.
    let mut st = [0u64; BCX_NSTATS];
    let a = bc_all(27, 3, 512, 128, 1, 1);
    let _ = emit(&a, VA, KB16, 2 * KB16, true, &mut st);
    assert_eq!((st[BCX_MODE_CNT + 27], st[BCX_MODE_RECT + 27]), (1, st[BCX_PARTIAL_RECT_BYTES]));
    // Exact pieces and whole jobs are not misses.
    let mut st = [0u64; BCX_NSTATS];
    let _ = emit(&base(), VA, KB16, 2 * KB16, true, &mut st);
    let _ = emit(&base(), VA, 0, base().bytes, true, &mut st);
    assert_eq!((st[BCX_PARTIAL_STILL], miss_sum(&st).0), (0, 0));
}

/// Random ranges over many layouts: the reasons partition BCX_PARTIAL_STILL (counts and rect bytes), mode_other's
/// histogram partitions mode_other, and the refused-family count is the eligible-shape reasons.
#[test]
fn miss_reasons_partition_random() {
    let mut rng = Rng(0x55aa);
    let mut seen = [0u64; BCM_N];
    for iter in 0..400u64 {
        let mode = [9u32, 10, 17, 18, 25, 26, 27, 5, 21][(iter % 9) as usize];
        let e = 3 + (iter & 1) as u32;
        if tex_eq_index(mode, 0, 0, e).is_none() { continue; }
        let mut a = bc_all(mode, e, 384 >> (e - 3), 150, 3, 2);
        match iter % 7 { 1 => a.plane[0].tail = 1, 2 => a.plane[0].block = 1, 3 => a.plane[0].level[0].ty = 2, _ => {} }
        let mut st = [0u64; BCX_NSTATS];
        for _ in 0..6 {
            let lo = rng.next() % a.bytes;
            let lo = if rng.next() & 1 == 0 { lo & !(KB16 - 1) } else { lo };
            let hi = (lo + 1 + rng.next() % (160 << 10)).min(a.bytes);
            let hi = if rng.next() & 1 == 0 { (hi.div_ceil(KB16) * KB16).min(a.bytes) } else { hi };
            let _ = emit(&a, VA, lo, hi, true, &mut st);
        }
        assert_eq!(miss_sum(&st), (st[BCX_PARTIAL_STILL], st[BCX_PARTIAL_RECT_BYTES]), "iter {iter}");
        let modes: u64 = st[BCX_MODE_CNT..BCX_MODE_CNT + BCX_MODE_BUCKETS].iter().sum();
        assert_eq!(modes, st[BCX_MISS + BCM_MODE_OTHER]);
        let eligible = st[BCX_MISS + BCM_UNALIGNED] + st[BCX_MISS + BCM_MULTI_ROW] + st[BCX_MISS + BCM_OTHER];
        assert!(st[BCX_REFUSED] <= eligible, "iter {iter}: refused {} > eligible-shape {}", st[BCX_REFUSED], eligible);
        for r in 0..BCM_N { seen[r] += st[BCX_MISS + r]; }
    }
    for r in [BCM_TAIL, BCM_NON_BC, BCM_MODE_OTHER, BCM_TX_TY, BCM_UNALIGNED, BCM_MULTI_ROW] {
        assert!(seen[r] > 0, "reason {r} exercised");
    }
    eprintln!("miss reasons random: {seen:?}");
}

fn bw_outcomes(coh: &Coherence) -> [u64; 8] {
    let s = coh.bc_exact_stats();
    [s[BCX_BW_NOT_OK], s[BCX_BW_TAIL], s[BCX_BW_ALREADY_WHOLE], s[BCX_BW_NO_SHAPE], s[BCX_BW_NOT_BOTH],
     s[BCX_BW_OVER_BUDGET], s[BCX_BW_OVERLAP], s[BCX_BLOCK_WIDENED]]
}

/// Each CONV_WIDEN_BLOCK range gets exactly one outcome, and each rule case the named reason.
#[test]
fn block_widen_outcomes() {
    let bw = CONV_WIDEN_BLOCK;
    let one = |coh: &mut Coherence, r: Vec<(StorId, u64, u64)>, flags: u32| -> [u64; 8] {
        let b = bw_outcomes(coh);
        let n0 = coh.bc_exact_stats()[BCX_BW_RANGES];
        let mut r = r;
        coh.widen_upload_ranges(&mut r, flags);
        let a = bw_outcomes(coh);
        let d: Vec<u64> = a.iter().zip(b.iter()).map(|(x, y)| x - y).collect();
        assert_eq!(d.iter().sum::<u64>(), coh.bc_exact_stats()[BCX_BW_RANGES] - n0, "one outcome per range");
        d.try_into().unwrap()
    };
    // [not_ok, tail, already_whole, no_shape, not_both, over_budget, overlap, widened]
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16)], bw), [0, 0, 0, 0, 0, 0, 0, 1], "widened");
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], true);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16)], bw), [1, 0, 0, 0, 0, 0, 0, 0], "writable");
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu), (0, 3, PartState::Gpu)], false);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16)], bw), [0, 0, 0, 0, 1, 0, 0, 0], "non-Both edge");
    let (mut coh, sid) = bc_storage(bc_all(9, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16)], bw), [0, 0, 1, 0, 0, 0, 0, 0], "already exact");
    assert_eq!(one(&mut coh, vec![(sid, 0, 64 << 10)], bw), [0, 0, 1, 0, 0, 0, 0, 0], "already whole block");
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[], false);
    assert_eq!(one(&mut coh, vec![(sid, (64 << 10) - 4096, (64 << 10) + 4096)], bw), [0, 0, 0, 0, 0, 1, 0, 0], "budget");
    // Two dirty quarters of one block: widening either needs the other's non-Both part.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 0, PartState::Cpu), (0, 2, PartState::Cpu)], false);
    assert_eq!(one(&mut coh, vec![(sid, 0, KB16), (sid, 2 * KB16, 3 * KB16)], bw), [0, 0, 0, 0, 2, 0, 0, 0], "peer not Both");
    // Two re-uploads over Both parts of one block: each would grow over the other range.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[], false);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16), (sid, 3 * KB16, 4 * KB16)], bw), [0, 0, 0, 0, 0, 0, 2, 0], "overlap");
    let mut a = bc_all(27, 3, 512, 128, 1, 1);
    a.plane[0].tail = 0;
    let (mut coh, sid) = bc_storage(a, &[], false);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16)], bw), [0, 1, 0, 0, 0, 0, 0, 0], "tail");
    // The step does not run without CONV_WIDEN_BLOCK.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu)], false);
    assert_eq!(one(&mut coh, vec![(sid, KB16, 2 * KB16)], CONV_WIDEN_BOTH | CONV_WIDEN_LEVEL), [0; 8]);
    assert_eq!(coh.bc_exact_stats()[BCX_BW_RANGES], 0);
    // Source attribution: a partial job left in a block-widen batch.
    let (mut coh, sid) = bc_storage(bc_all(27, 3, 512, 128, 1, 1), &[(0, 1, PartState::Cpu), (0, 3, PartState::Gpu)], false);
    let _ = coh.emit_jobs_batch_widen(&[(sid, KB16, 2 * KB16)], bw | CONV_WIDEN_BOTH);
    let s = coh.bc_exact_stats();
    assert_eq!((s[BCX_PARTIAL_STILL], s[BCX_PARTIAL_VIA_BLOCK_WIDEN], s[BCX_PARTIAL_VIA_MERGE]), (1, 1, 0));
    let _ = coh.emit_jobs_batch(&[(sid, KB16, 2 * KB16)], false);
    let s = coh.bc_exact_stats();
    assert_eq!((s[BCX_PARTIAL_STILL], s[BCX_PARTIAL_VIA_BLOCK_WIDEN]), (2, 1));
}

/// Random widening: the outcomes partition the examined ranges, and some ranges are really widened.
#[test]
fn block_widen_outcomes_partition_random() {
    let mut rng = Rng(0x7755);
    let mut tot = [0u64; 8];
    for iter in 0..200u64 {
        let mode = if iter % 3 == 0 { 27 } else { BC_EXACT_MODES[(iter % 6) as usize] };
        let e = 3 + (iter & 1) as u32;
        let all = bc_all(mode, e, 384 >> (e - 3), 150, 2, 1);
        let nparts = all.bytes.div_ceil(KB16) as usize;
        let (mut set, mut dirty) = (Vec::new(), Vec::new());
        for part in 0..nparts {
            let r = rng.next() % 10;
            if r < 2 {
                set.push((part / 4, part % 4, PartState::Cpu));
                dirty.push((part as u64 * KB16, ((part as u64 + 1) * KB16).min(all.bytes)));
            } else if r == 2 {
                set.push((part / 4, part % 4, PartState::Gpu));
            }
        }
        let (mut coh, sid) = bc_storage(all, &set, iter % 11 == 0);
        let ranges: Vec<(StorId, u64, u64)> = dirty.iter().map(|&(l, h)| (sid, l, h)).collect();
        if ranges.is_empty() { continue; }
        let _ = coh.emit_jobs_batch_widen(&ranges, CONV_WIDEN_BLOCK);
        let o = bw_outcomes(&coh);
        assert_eq!(o.iter().sum::<u64>(), coh.bc_exact_stats()[BCX_BW_RANGES], "iter {iter}");
        let s = coh.bc_exact_stats();
        assert_eq!(s[BCX_PARTIAL_VIA_BLOCK_WIDEN], s[BCX_PARTIAL_STILL]);
        for k in 0..8 { tot[k] += o[k]; }
    }
    assert!(tot[7] > 20 && tot[0] > 0 && tot[2] > 0, "outcomes exercised {tot:?}");
    eprintln!("block widen outcomes random [not_ok tail whole no_shape not_both budget overlap widened]: {tot:?}");
}

const KB128: u64 = 128 << 10;
const KB512: u64 = 512 << 10;

/// Every case of `cases` over `all`: the structure, and the exact jobs give the same texture as the original jobs.
fn sim_cases(all: &CohTexAll, cases: &[(u64, u64)], seed: u64, stats: &mut [u64; BCX_NSTATS]) -> u64 {
    let va = 0x7_0000_0000u64;
    let mut rng = Rng(seed | 1);
    let guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
    let mut cropped = 0u64;
    for &(lo, hi) in cases {
        let mut none = [0u64; BCX_NSTATS];
        let orig = emit(all, va, lo, hi, false, &mut none);
        let ex = emit(all, va, lo, hi, true, stats);
        if ex != orig { cropped += 1; }
        check_structure(all, va, &orig, &ex);
        let mut a = images(all, lo);
        let mut b = images(all, lo);
        simulate(all, va, &guest, &mut a, &orig);
        simulate(all, va, &guest, &mut b, &ex);
        assert!(a == b, "mode {} e {} [{lo:#x}, {hi:#x}): bytes differ", all.mode, all.plane[0].e);
    }
    cropped
}

#[test]
fn mode31_byte_identical_simulation() {
    // BC8 blocks are 256 x 256 elements, BC16 256 x 128: single blocks, clipped mips (128 x 128 in a 256 x 256 block:
    // three dead quadrants), several blocks per row and rows, NPOT edges, mips and array slices.
    let shapes: [(u32, u32, u32, u32); 7] =
        [(256, 256, 1, 1), (128, 128, 1, 2), (600, 300, 2, 2), (512, 200, 3, 1), (300, 90, 2, 3), (100, 520, 2, 1), (700, 130, 1, 1)];
    let mut rng = Rng(0x31_31);
    let (mut ranges, mut cropped, mut stats) = (0u64, 0u64, [0u64; BCX_NSTATS]);
    for e in [3u32, 4] {
        for &(w, h, levels, slices) in &shapes {
            let all = bc_all(31, e, w, h, levels, slices);
            let mut cases: Vec<(u64, u64)> = Vec::new();
            // Every 64 KiB-aligned range of 1..=10 eighths starting in the first 20 eighths of each slab and of every
            // level of slab 0 ...
            let p = &all.plane[0];
            let mut starts: Vec<u64> = Vec::new();
            for s in 0..u64::from(slices) { for a in 0..20u64 { starts.push(s * p.slab + a * KB64); } }
            for k in 1..levels as usize { for a in 0..10u64 { starts.push(p.level[k].base + a * KB64); } }
            for lo in starts {
                for n in 1..=10u64 {
                    let hi = lo + n * KB64;
                    if hi <= all.bytes { cases.push((lo, hi)); }
                }
            }
            // ... and random ranges (64 KiB / 16 KiB aligned and unaligned, crossing blocks, levels and slabs).
            for _ in 0..60 {
                let lo = rng.next() % all.bytes;
                let len = 1 + rng.next() % (1536 << 10);
                let g = [KB64, KB16, 1][(rng.next() % 3) as usize];
                let (lo, hi) = (lo / g * g, ((lo + len).div_ceil(g) * g).min(all.bytes));
                if lo < hi { cases.push((lo, hi)); }
            }
            ranges += cases.len() as u64;
            cropped += sim_cases(&all, &cases, u64::from(w * 7 + h + e), &mut stats);
        }
    }
    assert!(cropped > 500 && stats[BCX_EXACT_64K] > 0 && stats[BCX_EXACT_128K] > 0 && stats[BCX_EXACT_256K] > 0,
            "cropped {cropped} 64k {} 128k {} 256k {}", stats[BCX_EXACT_64K], stats[BCX_EXACT_128K], stats[BCX_EXACT_256K]);
    assert_eq!(stats[BCX_EXACT_16K] + stats[BCX_EXACT_32K], 0, "mode 31 has no 16 / 32 KiB pieces");
    eprintln!("mode 31 simulation: {ranges} ranges, {cropped} cropped, 64k={} 128k={} 256k={} pieces={} saved_jobs={} \
               refused={} partial_still={}", stats[BCX_EXACT_64K], stats[BCX_EXACT_128K], stats[BCX_EXACT_256K],
              stats[BCX_EXACT_PIECES], stats[BCX_PRESERVE_SAVED_JOBS], stats[BCX_REFUSED], stats[BCX_PARTIAL_STILL]);
}

/// Negative control for the simulation: mode 31 pieces whose rectangle ignores the block XOR change bytes at block (1,
/// 0).
#[test]
fn mode31_simulation_neg_control() {
    let va = 0x7_0000_0000u64;
    for e in [3u32, 4] {
        let all = bc_all(31, e, 512, 256, 1, 1);   // 2 blocks per row
        let mut rng = Rng(0xbad);
        let guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
        let p = &all.plane[0];
        let m = all.bc_exact_map(0, 0).unwrap();
        let j = m.min_log2;
        let (lo, hi) = (KB512, KB512 + (1 << j));   // block (1, 0)'s first piece
        let mut st = [0u64; BCX_NSTATS];
        let orig = emit(&all, va, lo, hi, false, &mut st);
        let mut bad = emit(&all, va, lo, hi, true, &mut st);
        assert_eq!(bad.len(), 1);
        let (x0, y0, x1, y1) = m.piece_rect(0, j, 0, 0).unwrap();   // block (0, 0)'s XOR (none)
        bad[0].param[6] = ((1 << p.bw) + x0) | (y0 << 16);
        bad[0].param[7] = (x1 - x0) | ((y1 - y0) << 16);
        let mut a = images(&all, 1);
        let mut b = images(&all, 1);
        simulate(&all, va, &guest, &mut a, &orig);
        simulate(&all, va, &guest, &mut b, &bad);
        assert!(a != b, "NEG e {e}: a crop without the block XOR must change bytes");
    }
}

/// Concrete mode 31 shapes: 128 x 64, 128 x 128 and 256 x 128 BC8 pieces, 128 x 64 and 256 x 64 BC16 pieces, the block
/// XOR at block (1, 0), refusals (unaligned, multi-row) and dropped pieces on a clipped 128 x 128 mip.
#[test]
fn mode31_piece_shapes() {
    let va = 0x7_0000_0000u64;
    let mut st = [0u64; BCX_NSTATS];
    let wh = |j: &CohConvertJob| (j.param[7] & 0xffff, j.param[7] >> 16);
    let xy = |j: &CohConvertJob| (j.param[6] & 0xffff, j.param[6] >> 16);
    // BC8: 256 x 256 element blocks, 2 per row, 2 rows.
    let all = bc_all(31, 3, 512, 512, 1, 1);
    for (lo, len, rect) in [(0, KB64, (128, 64)), (KB128, KB128, (128, 128)), (0, 4 * KB64, (256, 128)), (4 * KB64, 4 * KB64, (256, 128))] {
        let j = emit(&all, va, lo, lo + len, true, &mut st);
        assert_eq!(j.len(), 1, "[{lo:#x}, +{len:#x})");
        assert_eq!(j[0].param[5] & (1 | CONV_P5_LBLOCK), 1 | CONV_P5_LBLOCK);
        assert_eq!(wh(&j[0]), rect);
    }
    // [64K, 512K) of block 0: 64K + 128K + 256K pieces.
    let j = emit(&all, va, KB64, KB512, true, &mut st);
    assert_eq!(j.iter().map(|j| j.bytes).collect::<Vec<_>>(), vec![KB64, KB128, 4 * KB64]);
    // [448K, 576K): block 0's last eighth + block 1's first eighth (block 1's XOR puts its first eighth elsewhere).
    let j = emit(&all, va, 7 * KB64, 9 * KB64, true, &mut st);
    assert_eq!(j.len(), 2);
    assert!(xy(&j[1]).0 >= 256, "the second piece lies in block 1");
    // Unaligned (16 KiB) and across block rows: the original job.
    let j = emit(&all, va, KB16, KB64, true, &mut st);
    assert_eq!((j.len(), j[0].param[5] & 1), (1, 0));
    let j = emit_m(&all, va, KB512 + 7 * KB64, 2 * KB512 + KB64, true, false, &mut st);
    assert_eq!((j.len(), j[0].param[5] & 1), (1, 0));
    // Across block rows: block 1's last eighth + block 2's first eighth (both LROW pieces).
    let j = emit(&all, va, KB512 + 7 * KB64, 2 * KB512 + KB64, true, &mut st);
    assert_eq!(j.iter().map(|j| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW))).collect::<Vec<_>>(),
               vec![(KB64, 1 | CONV_P5_LBLOCK | CONV_P5_LROW); 2]);
    // BC16: 256 x 128 element blocks; 64 KiB is not one rectangle, 128 / 256 KiB are.
    let all = bc_all(31, 4, 512, 256, 1, 1);
    let j = emit(&all, va, 0, KB64, true, &mut st);
    assert_eq!((j.len(), j[0].param[5] & 1), (1, 0), "BC16 64 KiB refused (unaligned to its 128 KiB piece)");
    for (lo, len, rect) in [(0, KB128, (128, 64)), (KB128, KB128, (128, 64)), (0, 2 * KB128, (256, 64)), (2 * KB128, 2 * KB128, (256, 64))] {
        let j = emit(&all, va, lo, lo + len, true, &mut st);
        assert_eq!((j.len(), wh(&j[0])), (1, rect), "[{lo:#x}, +{len:#x})");
    }
    // Clipped 128 x 128 BC8 mip in one 256 x 256 block: 3/4 of every 128 KiB quarter set is padding.
    let all = bc_all(31, 3, 128, 128, 1, 1);
    let m = all.bc_exact_map(0, 0).unwrap();
    let live: Vec<u64> = (0..8u64).filter(|&i| { let (x0, y0, _, _) = m.piece_rect(i * KB64, 16, 0, 0).unwrap(); x0 < 128 && y0 < 128 }).collect();
    assert_eq!(live.len(), 2, "two live 64 KiB eighths (128 x 64 each)");
    for i in 0..8u64 {
        let j = emit(&all, va, i * KB64, (i + 1) * KB64, true, &mut st);
        if j.is_empty() { continue; }   // padding only: the original job is skipped too
        if live.contains(&i) {
            assert_eq!((j.len(), j[0].param[5] & 1, wh(&j[0])), (1, 1, (128, 64)), "live eighth {i}");
        } else {
            assert_eq!((j.len(), j[0].param[5] & 1), (1, 0), "dead eighth {i}: only piece of a live block, refused");
        }
    }
    // The whole block's first half as pieces: the dead eighths are dropped, the live ones emitted.
    let j = emit(&all, va, 0, KB512, true, &mut st);
    assert!(j.len() == 1 && j[0].param[5] & 1 == 1, "whole level");
    let mut st2 = [0u64; BCX_NSTATS];
    let j = emit(&all, va, 0, 4 * KB64, true, &mut st2);
    assert!(j.iter().all(|j| j.param[5] & (1 | CONV_P5_LBLOCK) == 1 | CONV_P5_LBLOCK) && !j.is_empty());
    let cover: u64 = j.iter().map(|j| u64::from((j.param[7] & 0xffff) * (j.param[7] >> 16))).sum();
    let want = (0..4u64).filter(|i| live.contains(i)).count() as u64 * 128 * 64;
    assert_eq!(cover, want, "exactly the live eighths of [0, 256K)");
}

#[test]
fn miss_reasons_and_log2_classes() {
    // Mode 31 is eligible: an unaligned BC16 64 KiB chunk misses as `unaligned`, a row-crossing range as `multi_row`.
    let all = bc_all(31, 4, 512, 256, 1, 1);
    assert_eq!(one_reason(&all, 0, KB64), BCM_UNALIGNED);
    assert_eq!(one_reason(&all, KB512 + 2 * KB128, 2 * KB512 + KB128), BCM_MULTI_ROW);
    // 4 KiB and 256 B layouts: ranges over several rows report BCM_MULTI_ROW, ranges inside one row BCM_LOG2_NE16; the
    // size classes and the multi-row counts are exact.
    let a12 = bc_all_l(5, 3, 12, 256, 64, 1, 1);   // 32 x 16 element blocks: pitch 8 (32 KiB rows), 4 rows
    assert_eq!(one_reason(&a12, 16 << 10, 48 << 10), BCM_MULTI_ROW);
    assert_eq!(one_reason(&a12, 4096 + 256, 8192), BCM_LOG2_NE16);
    let mut st = [0u64; BCX_NSTATS];
    let _ = emit_m(&a12, VA, 16 << 10, 48 << 10, true, false, &mut st);   // rows 0..1, not whole rows
    let _ = emit_m(&a12, VA, 4096 + 256, 8192, true, false, &mut st);     // one row, sub-block
    let _ = emit_m(&all, VA, 0, KB64, true, false, &mut st);
    let _ = emit_m(&bc_all(27, 3, 512, 128, 1, 1), VA, KB16, 2 * KB16, true, false, &mut st);
    assert_eq!(st[BCX_L_CNT..BCX_L_CNT + BCX_L_CLASSES], [0, 2, 1, 1, 0]);
    assert_eq!(st[BCX_L_MROW..BCX_L_MROW + BCX_L_CLASSES], [0, 1, 0, 0, 0]);
    let rects: u64 = st[BCX_L_RECT..BCX_L_RECT + BCX_L_CLASSES].iter().sum();
    assert_eq!(rects, st[BCX_PARTIAL_RECT_BYTES]);
    assert_eq!(st[BCX_L_CNT..BCX_L_CNT + BCX_L_CLASSES].iter().sum::<u64>(), st[BCX_PARTIAL_STILL]);
}

#[test]
fn block_widening_mode31_and_rows() {
    let bw = CONV_WIDEN_BLOCK;
    let via = |coh: &Coherence| { let s = coh.bc_exact_stats(); (s[BCX_BW_VIA_EXACT], s[BCX_BW_VIA_BLOCK], s[BCX_BW_VIA_ROWS]) };
    // Mode 31 BC16: a dirty 64 KiB chunk (page 0) whose 64 KiB partner (page 1) is Both -> one exact 128 x 64 piece.
    let cpu4 = |page: usize| (0..4).map(move |p| (page, p, PartState::Cpu));
    let (mut coh, sid) = bc_storage(bc_all(31, 4, 512, 256, 1, 1), &cpu4(0).collect::<Vec<_>>(), false);
    let j = coh.emit_jobs_batch_widen(&[(sid, 0, KB64)], bw);
    assert_eq!(j.len(), 1);
    assert_eq!((j[0].bytes, j[0].param[5] & (1 | CONV_P5_LBLOCK), j[0].param[7]), (KB128, 1 | CONV_P5_LBLOCK, 128 | (64 << 16)));
    assert_eq!((coh.bc_exact_stats()[BCX_BLOCK_WIDEN_BYTES], via(&coh)), (KB64, (1, 0, 0)));
    // ... in block 1 (512 KiB on): the second 64 KiB of an aligned 128 KiB piece snaps down to the piece's start.
    let (mut coh, sid) = bc_storage(bc_all(31, 4, 512, 256, 1, 1), &cpu4(9).collect::<Vec<_>>(), false);
    let mut r = vec![(sid, 9 * KB64, 10 * KB64)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!(r, vec![(sid, 8 * KB64, 10 * KB64)], "snapped to its aligned 128 KiB piece");
    // ... refused when the partner is not Both (any part of it).
    for state in [PartState::Gpu, PartState::Cpu, PartState::Stale, PartState::None] {
        let mut set: Vec<_> = cpu4(0).collect();
        set.push((1, 2, state));
        let (mut coh, sid) = bc_storage(bc_all(31, 4, 512, 256, 1, 1), &set, false);
        let mut r = vec![(sid, 0, KB64)];
        coh.widen_upload_ranges(&mut r, bw);
        assert_eq!(r, vec![(sid, 0, KB64)], "{state:?} partner");
        assert_eq!(coh.bc_exact_stats()[BCX_BW_NOT_BOTH], 1);
    }
    // Mode 31 BC8: a 16 KiB-granular dirty range snaps to its 64 KiB eighth (48 KiB added).
    let (mut coh, sid) = bc_storage(bc_all(31, 3, 512, 512, 1, 1), &[(0, 1, PartState::Cpu)], false);
    let j = coh.emit_jobs_batch_widen(&[(sid, KB16, 2 * KB16)], bw);
    assert_eq!((j.len(), j[0].bytes, j[0].param[5] & 1, j[0].param[7]), (1, KB64, 1, 128 | (64 << 16)));
    // 4 KiB layout (32 x 16 BC8 blocks, pitch 8 = 32 KiB rows): a sub-block range snaps to its 4 KiB block ...
    let a12 = || bc_all_l(5, 3, 12, 256, 64, 1, 1);
    let (mut coh, sid) = bc_storage(a12(), &[], false);
    let mut r = vec![(sid, 4096 + 256, 8192 - 512)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!((r[0], via(&coh)), ((sid, 4096, 8192), (0, 1, 0)));
    // ... and a range across two block rows (not whole rows) to those whole rows.
    let (mut coh, sid) = bc_storage(a12(), &[(0, 1, PartState::Cpu), (0, 2, PartState::Cpu)], false);
    // 256x64 [16K, 48K) and 512x64 [32K, 96K) are two pieces each: no extra blit, so they are split into 2 LROW pieces.
    let jm_small = coh.emit_jobs_batch(&[(sid, KB16, 3 * KB16)], false);
    assert_eq!(jm_small.iter().map(|j| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW))).collect::<Vec<_>>(),
               vec![(KB16, 1 | CONV_P5_LBLOCK | CONV_P5_LROW); 2],
               "64 KiB 2-piece mrow (0 extra blits) splits with no preserve");
    let (mut coh_big, sid_big) = bc_storage(bc_all_l(5, 3, 12, 512, 64, 1, 1), &[], false);
    let jm = coh_big.emit_jobs_batch(&[(sid_big, 2 * KB16, 6 * KB16)], false);
    assert_eq!(jm.iter().map(|j| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW), j.param[6], j.param[7])).collect::<Vec<_>>(),
               vec![(2 * KB16, 1 | CONV_P5_LBLOCK | CONV_P5_LROW, 256, 256 | (16 << 16)),
                    (2 * KB16, 1 | CONV_P5_LBLOCK | CONV_P5_LROW, 16 << 16, 256 | (16 << 16))],
               "row 0 blocks 8..15 + row 1 blocks 0..7, no preserve");
    let j = coh.emit_jobs_batch_widen(&[(sid, KB16, 3 * KB16)], bw);
    assert_eq!((j.len(), j[0].bytes, j[0].param[5] & 1, j[0].param[6], j[0].param[7]), (1, KB64, 1, 0, 256 | (32 << 16)),
               "whole rows 0..1: the original rect, whole");
    assert_eq!(via(&coh), (0, 0, 1));
    // ... not when a part of those rows is not Both, nor past the budget (pitch 16: 64 KiB rows).
    let (mut coh, sid) = bc_storage(a12(), &[(0, 1, PartState::Cpu), (0, 2, PartState::Cpu), (0, 0, PartState::Gpu)], false);
    let mut r = vec![(sid, KB16, 3 * KB16)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!((r[0], coh.bc_exact_stats()[BCX_BW_NOT_BOTH]), ((sid, KB16, 3 * KB16), 1));
    let (mut coh, sid) = bc_storage(bc_all_l(5, 3, 12, 512, 64, 1, 1), &[], false);
    let mut r = vec![(sid, 3 * KB16, 5 * KB16)];
    coh.widen_upload_ranges(&mut r, bw);
    assert_eq!((r[0], coh.bc_exact_stats()[BCX_BW_OVER_BUDGET]), ((sid, 3 * KB16, 5 * KB16), 1));
}

/// Random widening over mode 31 and 4 KiB and 64 KiB layouts, growth to whole rows included: every widened byte is dirty
/// or Both, and the texture is the same as without widening when guest and texture agree outside the dirty ranges.
#[test]
fn block_widening_rows_random_sound() {
    let va = VA;
    let mut rng = Rng(0x5157);
    let mut via = [0u64; 3];
    for iter in 0..240u64 {
        let e = 3 + (iter & 1) as u32;
        let all = match iter % 4 {
            0 => bc_all(31, e, 600 >> (e - 3), 300, 2, 1),
            1 => bc_all_l(5, e, 12, 300 >> (e - 3), 70, 2, 1),
            2 => bc_all_l(21, e, 12, 130, 90, 1, 2),
            _ => bc_all(9, e, 700 >> (e - 3), 150, 2, 1),
        };
        let nparts = all.bytes.div_ceil(KB16) as usize;
        let (mut set, mut dirty) = (Vec::new(), Vec::new());
        for part in 0..nparts {
            let r = rng.next() % 12;
            if r < 2 {
                set.push((part / 4, part % 4, PartState::Cpu));
                dirty.push((part as u64 * KB16, ((part as u64 + 1) * KB16).min(all.bytes)));
            } else if r == 2 {
                set.push((part / 4, part % 4, PartState::Gpu));
            }
        }
        let (mut coh, sid) = bc_storage(all, &set, false);
        let ranges: Vec<(StorId, u64, u64)> = dirty.iter().map(|&(l, h)| (sid, l, h)).collect();
        if ranges.is_empty() { continue; }
        let exact = coh.emit_jobs_batch(&ranges, false);
        let wide = coh.emit_jobs_batch_widen(&ranges, CONV_WIDEN_BLOCK);
        let s = coh.bc_exact_stats();
        for (k, at) in [BCX_BW_VIA_EXACT, BCX_BW_VIA_BLOCK, BCX_BW_VIA_ROWS].into_iter().enumerate() { via[k] += s[at]; }
        let st = coh.stor(sid).unwrap();
        for j in &wide {
            let (lo, hi) = (j.va - va, j.va - va + j.bytes);
            let mut a = lo & !(KB16 - 1);
            while a < hi {
                let d = dirty.iter().any(|&(l, h)| l <= a && a < h);
                assert!(d || Coherence::bytes_all_both(st, a.max(lo), (a + KB16).min(hi)), "widened over a non-Both part");
                a += KB16;
            }
        }
        let all = coh.stor(sid).unwrap().tex_all.as_ref().unwrap().as_ref().clone();
        let mut guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
        let mut a = images(&all, iter);
        let full = { let mut s = [0u64; BCX_NSTATS]; emit(&all, va, 0, all.bytes, false, &mut s) };
        simulate(&all, va, &guest, &mut a, &full);
        for &(l, h) in &dirty { for b in &mut guest[l as usize..h as usize] { *b = b.wrapping_add(0x3b); } }
        let mut b = a.clone();
        simulate(&all, va, &guest, &mut a, &exact);
        simulate(&all, va, &guest, &mut b, &wide);
        assert!(a == b, "iter {iter}: widened batch differs");
    }
    assert!(via.iter().all(|&v| v > 5), "every snap exercised {via:?}");
    eprintln!("block widening random: via exact / block / rows = {via:?}, all sound");
}

/// tex_layout.c plane() blocks[]: the layout block log2 of each swizzle mode (0: no 2D BC layout).
const MODE_LOG2: [u32; 32] = [8, 8, 8, 0, 0, 12, 12, 0, 0, 16, 16, 0, 0, 0, 0, 0, 0, 16, 16, 0, 0, 12, 12, 0, 16, 16, 16, 16, 19, 0, 0, 19];

/// What `bc_mrow_ok` relies on, for every eligible equation row: each block of the level is a bijection of its elements
/// onto its own 2^log2 bytes (`block_addrs` asserts it), at positions whose outer bits the equation XORs in and at
/// several slices. So whole layout blocks are exactly their elements.
#[test]
fn mrow_blocks_are_bijections() {
    let mut eligible = Vec::new();
    for mode in 1..32u32 {
        let log2 = MODE_LOG2[mode as usize];
        if log2 == 0 { continue; }
        for e in [3u32, 4] {
            if tex_eq_index(mode, 0, 0, e).is_none() { continue; }
            let all = bc_all_l(mode, e, log2, 64 << (log2 / 2), 32 << (log2 / 2), 1, 4);
            if !all.bc_mrow_ok(0, 0) { continue; }
            let p = &all.plane[0];
            for c in [0u32, 1, 2, 3, 5, 6, 7, 9, 13, 15] {
                for r in [0u32, 1, 2, 3, 6, 7, 11] {
                    for z in [0u32, 1, 3] {
                        let addrs = block_addrs(p, c, r, z);
                        assert_eq!(addrs.len() << e, 1usize << log2, "mode {mode} e {e}: the block's elements fill it");
                    }
                }
            }
            eligible.push((mode, e));
        }
    }
    // Modes with 4 KiB (5, 6, 21, 22) and 256 B blocks (1, 2) and all with 64 and 512 KiB blocks are eligible.
    for mode in [1u32, 2, 5, 6, 21, 22, 9, 10, 17, 18, 25, 26, 27, 31] {
        for e in [3u32, 4] {
            if tex_eq_index(mode, 0, 0, e).is_some() {
                assert!(eligible.contains(&(mode, e)), "mode {mode} e {e} eligible");
            }
        }
    }
    eprintln!("mrow-eligible (mode, e): {eligible:?}");
}

/// Concrete 4 KiB-block shapes: tail of the first row, whole middle rows, head of the last row; LROW on the partial rows
/// only, including counts and refusals.
#[test]
fn mrow_piece_shapes_and_stats() {
    let va = 0x7_0000_0000u64;
    let f = |j: &CohConvertJob| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW), j.param[6], j.param[7]);
    const W: u32 = 1 | CONV_P5_LBLOCK;
    const R: u32 = 1 | CONV_P5_LBLOCK | CONV_P5_LROW;
    let a12 = bc_all_l(5, 3, 12, 256, 128, 1, 1);   // 32 x 16 BC8 blocks: pitch 8 (32 KiB rows), 8 rows
    let mut st = [0u64; BCX_NSTATS];
    // [16K, 80K): row 0 blocks 4..7 | row 1 whole | row 2 blocks 0..3 (mrow_min=0: only the geometry).
    let j = emit_m_min(&a12, va, 16 << 10, 80 << 10, true, true, 0, &mut st);
    assert_eq!(j.iter().map(f).collect::<Vec<_>>(), vec![
        (16 << 10, R, 128, 128 | (16 << 16)),
        (32 << 10, W, 16 << 16, 256 | (16 << 16)),
        (16 << 10, R, 32 << 16, 128 | (16 << 16)),
    ]);
    let rect = 256u64 * 48 * 8;
    assert_eq!((st[BCX_MROW_JOBS], st[BCX_MROW_PIECES], st[BCX_MROW_SAVED_BYTES], st[BCX_MROW_REFUSED]), (1, 3, rect, 0));
    assert_eq!((st[BCX_PRESERVE_SAVED_JOBS], st[BCX_PRESERVE_SAVED_BYTES], st[BCX_PARTIAL_STILL]), (1, rect, 0));
    // [32K, 112K): rows 1..2 whole (one middle piece, no LROW) + row 3 blocks 0..3 (LROW).
    let j = emit(&a12, va, 32 << 10, 112 << 10, true, &mut st);
    assert_eq!(j.iter().map(f).collect::<Vec<_>>(), vec![(64 << 10, W, 16 << 16, 256 | (32 << 16)), (16 << 10, R, 48 << 16, 128 | (16 << 16))]);
    // [20K, 36K): row 0 block 5..7 + row 1 block 0 (no middle).
    let j = emit_m_min(&a12, va, 20 << 10, 36 << 10, true, true, 0, &mut st);
    assert_eq!(j.iter().map(f).collect::<Vec<_>>(), vec![(12 << 10, R, 160, 96 | (16 << 16)), (4 << 10, R, 16 << 16, 32 | (16 << 16))]);
    // Unaligned to the 4 KiB block (no proven sub-block piece at 4 KiB): refused, the original job, counted.
    let mut st = [0u64; BCX_NSTATS];
    let j = emit(&a12, va, (16 << 10) + 256, 48 << 10, true, &mut st);
    assert_eq!((j.len(), j[0].param[5] & 1, st[BCX_MROW_REFUSED], st[BCX_PARTIAL_STILL]), (1, 0, 1, 1));
    // Without multi-row pieces the job is not split.
    let mut s0 = [0u64; BCX_NSTATS];
    let off = emit_m(&a12, va, 16 << 10, 80 << 10, true, false, &mut s0);
    let mut sx = [0u64; BCX_NSTATS];
    assert_eq!(off, emit(&a12, va, 16 << 10, 80 << 10, false, &mut sx));
    assert_eq!((s0[BCX_MROW_JOBS], s0[BCX_MROW_REFUSED], s0[BCX_PARTIAL_STILL]), (0, 0, 1));
    // A level 200 elements wide (pitch 7, block 6 holds elements 192..199): live, so it is split. A first row that is
    // only padding can't occur, because the pitch just covers the level. Row 2 of this 40-row level still has 8 live
    // rows.
    let a = bc_all_l(5, 3, 12, 200, 40, 1, 1);
    let rowb = u64::from(a.plane[0].level[0].pitch) << 12;
    let j = emit_m_min(&a, va, 6 << 12, rowb + (1 << 12), true, true, 0, &mut st);
    assert_eq!(j.iter().map(f).collect::<Vec<_>>(), vec![(4 << 10, R, 192, 8 | (16 << 16)), (4 << 10, R, 16 << 16, 32 | (16 << 16))]);
    // Mode 9 (64 KiB): a multi-row range that ends inside blocks gives LROW pieces of blocks on both partial rows.
    let a9 = bc_all(9, 3, 512, 128, 1, 1);   // 128 x 64 blocks, pitch 4, 2 rows
    let j = emit(&a9, va, 3 * KB64 + 3 * KB16, 4 * KB64 + KB16, true, &mut st);
    assert_eq!(j.iter().map(|j| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW))).collect::<Vec<_>>(), vec![(KB16, R); 2]);
    // Mode 27 (64 KiB, no pieces of blocks): block-aligned multi-row ranges split, unaligned ones refuse.
    let a27 = bc_all(27, 3, 512, 192, 1, 1);   // pitch 4, 3 rows
    let j = emit(&a27, va, 3 * KB64, 9 * KB64, true, &mut st);
    assert_eq!(j.iter().map(|j| (j.bytes, j.param[5] & (1 | CONV_P5_LBLOCK | CONV_P5_LROW))).collect::<Vec<_>>(),
               vec![(KB64, R), (4 * KB64, W), (KB64, R)]);
    let j = emit(&a27, va, 3 * KB64 + KB16, 5 * KB64, true, &mut st);
    assert_eq!((j.len(), j[0].param[5] & 1), (1, 0));
}

/// Simulation of the multi-row pieces over 256 B to 512 KiB blocks (both BC sizes, NPOT, mips, slices): every element is
/// as the original jobs leave it. The structure (order, disjoint rectangles, LROW only on partial rows, sparse cells) is
/// checked per range.
#[test]
fn mrow_byte_identical_simulation() {
    let va = 0x7_0000_0000u64;
    let mut rng = Rng(0x59b);
    let (mut ranges, mut split, mut st) = (0u64, 0u64, [0u64; BCX_NSTATS]);
    let mut lrow_pieces = 0u64;
    let shapes: [(u32, u32, u32, u32); 5] = [(256, 128, 2, 1), (200, 100, 3, 2), (96, 300, 2, 1), (300, 70, 1, 2), (520, 64, 2, 1)];
    for mode in [5u32, 6, 21, 22, 1, 2, 9, 17, 26, 27, 31] {
        let log2 = MODE_LOG2[mode as usize];
        for e in [3u32, 4] {
            if tex_eq_index(mode, 0, 0, e).is_none() { continue; }
            for &(w, h, levels, slices) in &shapes {
                let sc = if log2 >= 16 { 4 } else { 1 };   // big blocks: bigger textures (several rows)
                let all = bc_all_l(mode, e, log2, w * sc, h * sc, levels, slices);
                let guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
                let unit = if log2 >= 16 { KB16 } else { 4096 };
                let mut cases: Vec<(u64, u64)> = Vec::new();
                for s in 0..u64::from(slices) {
                    let slab = s * all.plane[0].slab;
                    for a in 0..24u64 {
                        for n in [1u64, 2, 3, 4, 5, 7, 9, 12, 17] {
                            let (lo, hi) = (slab + a * unit * 3, slab + (a * 3 + n) * unit);
                            if hi <= all.bytes { cases.push((lo, hi)); }
                        }
                    }
                }
                for _ in 0..30 {
                    let lo = rng.next() % all.bytes;
                    let len = 1 + rng.next() % (all.plane[0].slab / 2).max(1);
                    let (lo, hi) = if rng.next() & 1 == 0 { (lo & !(unit - 1), ((lo + len).div_ceil(unit) * unit).min(all.bytes)) } else { (lo, (lo + len).min(all.bytes)) };
                    if lo < hi { cases.push((lo, hi)); }
                }
                for (lo, hi) in cases {
                    let mut none = [0u64; BCX_NSTATS];
                    let orig = emit(&all, va, lo, hi, false, &mut none);
                    let m0 = st[BCX_MROW_JOBS];
                    let ex = emit(&all, va, lo, hi, true, &mut st);
                    if st[BCX_MROW_JOBS] != m0 { split += 1; }
                    lrow_pieces += ex.iter().filter(|j| j.param[5] & CONV_P5_LROW != 0).count() as u64;
                    assert!(ex.iter().all(|j| j.param[5] & CONV_P5_LROW == 0 || j.param[5] & (1 | CONV_P5_LBLOCK) == 1 | CONV_P5_LBLOCK),
                            "LROW only on whole exact pieces");
                    check_structure(&all, va, &orig, &ex);
                    let mut a = images(&all, lo);
                    let mut b = images(&all, lo);
                    simulate(&all, va, &guest, &mut a, &orig);
                    simulate(&all, va, &guest, &mut b, &ex);
                    assert!(a == b, "mode {mode} e {e} {w}x{h}x{levels}x{slices} [{lo:#x}, {hi:#x}): bytes differ");
                    ranges += 1;
                }
            }
        }
    }
    assert!(split > 2000 && lrow_pieces > split && st[BCX_MROW_PIECES] >= st[BCX_MROW_JOBS] && st[BCX_MROW_REFUSED] > 0,
            "split={split} lrow={lrow_pieces}");
    eprintln!("mrow simulation: {ranges} ranges, {split} split jobs-ranges, mrow_jobs={} pieces={} lrow_pieces={lrow_pieces} \
               saved_kib={} refused={} partial_still={}",
              st[BCX_MROW_JOBS], st[BCX_MROW_PIECES], st[BCX_MROW_SAVED_BYTES] >> 10, st[BCX_MROW_REFUSED], st[BCX_PARTIAL_STILL]);
}

/// Negative controls: (1) a partial-row piece without LROW loses sparse cells of the original rectangle; (2) one
/// stretched a layout block outside its bytes (whole = 1, no preserve) changes bytes; (3) so do the pieces of an
/// unaligned row, cut at the enclosing whole blocks as if the alignment were not checked.
#[test]
fn mrow_neg_controls() {
    let va = 0x7_0000_0000u64;
    let all = bc_all_l(21, 3, 12, 512, 128, 1, 1);   // 64 KiB rows: 3 rows -> 192 KiB
    let p = &all.plane[0];
    let v = &p.level[0];
    let mut rng = Rng(0xbad);
    let guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
    let mut st = [0u64; BCX_NSTATS];
    let orig = emit(&all, va, 40 << 10, 148 << 10, false, &mut st);
    let ex = emit(&all, va, 40 << 10, 148 << 10, true, &mut st);
    assert_eq!(ex.len(), 3);
    assert_eq!(sparse_cells(p, v, &ex), sparse_cells(p, v, &orig));
    // (1)
    let mut no_lrow = ex.clone();
    for j in &mut no_lrow { j.param[5] &= !CONV_P5_LROW; }
    assert_ne!(sparse_cells(p, v, &no_lrow), sparse_cells(p, v, &orig), "NEG 1: dropping LROW must lose residency");
    let sim = |jobs: &[CohConvertJob]| { let mut im = images(&all, 3); simulate(&all, va, &guest, &mut im, jobs); im };
    let want = sim(&orig);
    assert!(sim(&ex) == want);
    // (2) the first-row tail (blocks 10..15) given block 9 too.
    let mut wide = ex.clone();
    wide[0].param[6] -= 32;
    wide[0].param[7] += 32;
    assert!(sim(&wide) != want, "NEG 2: a piece rect past its bytes must change bytes");
    // (3) an unaligned range's rows cut at the enclosing whole blocks (the alignment check skipped).
    let (lo, hi) = ((40 << 10) + 1024, (148 << 10) - 512);
    let orig_u = emit(&all, va, lo, hi, false, &mut st);
    let mut bad = emit(&all, va, 40 << 10, 148 << 10, true, &mut st);
    for j in &mut bad { let base = j.va.wrapping_add(u64::from(j.param[3]) | u64::from(j.param[4]) << 32); let (a, b) = (j.va.max(va + lo), (j.va + j.bytes).min(va + hi));
        j.va = a; j.bytes = b - a; let nb = base.wrapping_sub(a); j.param[3] = nb as u32; j.param[4] = (nb >> 32) as u32; }
    let mut a = images(&all, 9);
    let mut b = images(&all, 9);
    simulate(&all, va, &guest, &mut a, &orig_u);
    simulate(&all, va, &guest, &mut b, &bad);
    assert!(a != b, "NEG 3: whole-block pieces of an unaligned range must change bytes");
}

/// When multi-row splits and level promotions are worth it: large and medium jobs split into 3 pieces, a tiny one (3
/// pieces, at most 16 KiB) stays one job (`BCX_MROW_SMALL_SKIP`) with the same bytes, and `CONV_WIDEN_LEVEL` adds at most
/// 256 KiB (`BCX_LEVEL_CAP_REFUSED`).
#[test]
fn widen_level_cap_and_small_mip_mrow_cutoff() {
    assert_eq!(CONV_WIDEN_LEVEL_MAX_EXTRA, 256 << 10);
    assert_eq!(BCX_MROW_MIN_PRESERVE_PER_JOB, 16 << 10);

    // (1) 512x128 BC8, 4 KiB blocks, 40..148 KiB: 192 KiB of rectangle for one extra blit, so it splits into 3 pieces.
    let va = 0x7_0000_0000u64;
    let large = bc_all_l(21, 3, 12, 512, 128, 1, 1);
    let mut st_large = [0u64; BCX_NSTATS];
    let ex_large = emit(&large, va, 40 << 10, 148 << 10, true, &mut st_large);
    assert_eq!(ex_large.len(), 3, "large mip multi-row must still split into 3 exact pieces");
    assert_eq!(st_large[BCX_MROW_JOBS], 1);
    assert_eq!(st_large[BCX_MROW_SMALL_SKIP], 0);
    assert!(st_large[BCX_MROW_SAVED_BYTES] >= 192 << 10);

    // (2a) 256x128 BC8, 4 KiB blocks, 20..76 KiB: 96 KiB for one extra blit, splits into 3 pieces.
    let med = bc_all_l(21, 3, 12, 256, 128, 1, 1);
    let mut st_med = [0u64; BCX_NSTATS];
    let mut st_med_orig = [0u64; BCX_NSTATS];
    let orig_med = emit(&med, va, 20 << 10, 76 << 10, false, &mut st_med_orig);
    let ex_med = emit(&med, va, 20 << 10, 76 << 10, true, &mut st_med);
    assert_eq!(ex_med.len(), 3, "96 KiB / 3-piece l12 mrow (> 16 KiB/extra blit) must split into 3 exact pieces");
    assert!(ex_med.iter().all(|j| j.param[5] & (1 | CONV_P5_LBLOCK) == (1 | CONV_P5_LBLOCK)));
    assert_eq!(st_med[BCX_MROW_JOBS], 1);
    assert_eq!(st_med[BCX_MROW_SMALL_SKIP], 0);
    {
        let mut rng = Rng(0x79b);
        let guest: Vec<u8> = (0..med.bytes).map(|_| rng.next() as u8).collect();
        let mut im_a = images(&med, 5);
        let mut im_b = images(&med, 5);
        simulate(&med, va, &guest, &mut im_a, &orig_med);
        simulate(&med, va, &guest, &mut im_b, &ex_med);
        assert!(im_a == im_b, "split 96 KiB l12 mrow must be byte-identical to original");
    }

    // (2b) 32x16 BC8, 256 B blocks (1 KiB per row), [256, 2560): 3 rows, but only 3 KiB of rectangle, so it stays one
    // job.
    let tiny = bc_all_l(1, 3, 8, 32, 16, 1, 1);
    let mut st_tiny = [0u64; BCX_NSTATS];
    let mut st_orig = [0u64; BCX_NSTATS];
    let orig_tiny = emit(&tiny, va, 256, 2560, false, &mut st_orig);
    let ex_tiny = emit(&tiny, va, 256, 2560, true, &mut st_tiny);
    assert_eq!(ex_tiny.len(), 1, "tiny mip multi-row (<= 16 KiB for 3 pieces) must collapse to 1 job");
    assert_eq!(ex_tiny[0].param[5] & 1, 0, "collapsed tiny mrow stays a single partial job");
    assert_eq!(st_tiny[BCX_MROW_SMALL_SKIP], 1);
    assert_eq!(st_tiny[BCX_MROW_JOBS], 0);
    // The tiny mip gives the same bytes:
    let mut rng = Rng(0x65c);
    let guest: Vec<u8> = (0..tiny.bytes).map(|_| rng.next() as u8).collect();
    let mut im_a = images(&tiny, 7);
    let mut im_b = images(&tiny, 7);
    simulate(&tiny, va, &guest, &mut im_a, &orig_tiny);
    simulate(&tiny, va, &guest, &mut im_b, &ex_tiny);
    assert!(im_a == im_b, "collapsed tiny mrow must be byte-identical to original");

    // (3) A level of 1024x1024 BC16 elements (16 MiB).
    let big = bc_all(21, 4, 1024, 1024, 1, 1);
    assert_eq!(big.bytes, 16 << 20);
    let (mut coh, sid) = bc_storage(big, &[], false);

    // [0, 8 MiB): 8 MiB extra, refused.
    let mut r_8m = vec![(sid, 0u64, 8 << 20)];
    let (_, promos_8m) = coh.widen_upload_ranges(&mut r_8m, CONV_WIDEN_LEVEL);
    assert_eq!(promos_8m, 0, "8 MiB extra Both promotion on 16 MiB mip0 must be refused");
    assert_eq!(r_8m, vec![(sid, 0u64, 8 << 20)]);
    assert_eq!(coh.bc_exact_stats()[BCX_LEVEL_CAP_REFUSED], 1);

    // [0, 16 MiB - 272 KiB): 272 KiB extra, refused.
    let mut r_over = vec![(sid, 0u64, (16 << 20) - (272 << 10))];
    let (_, promos_over) = coh.widen_upload_ranges(&mut r_over, CONV_WIDEN_LEVEL);
    assert_eq!(promos_over, 0, "272 KiB extra (> 256 KiB cap) must be refused");
    assert_eq!(coh.bc_exact_stats()[BCX_LEVEL_CAP_REFUSED], 2);

    // [0, 16 MiB - 256 KiB): 256 KiB extra, promoted.
    let mut r_ok = vec![(sid, 0u64, (16 << 20) - (256 << 10))];
    let (_, promos_ok) = coh.widen_upload_ranges(&mut r_ok, CONV_WIDEN_LEVEL);
    assert_eq!(promos_ok, 1, "256 KiB extra (<= 256 KiB cap) must still promote to whole level");
    assert_eq!(r_ok, vec![(sid, 0u64, 16 << 20)]);
    assert_eq!(coh.bc_exact_stats()[BCX_LEVEL_CAP_REFUSED], 2);
}

/// Multi-row jobs with 4 KiB blocks: two pieces are never skipped, however small; three are split above 16 KiB of
/// rectangle and stay one job at 16 KiB or less.
#[test]
fn l12_np2_np3_mrow_regression() {
    let va = 0x7_0000_0000u64;
    let check_split = |all: &CohTexAll, lo: u64, hi: u64, expect_np: usize, expect_rect: u64, label: &str| {
        let mut st = [0u64; BCX_NSTATS];
        let mut st_orig = [0u64; BCX_NSTATS];
        let orig = emit(all, va, lo, hi, false, &mut st_orig);
        let ex = emit(all, va, lo, hi, true, &mut st);
        assert_eq!(ex.len(), expect_np, "{label}: expected {expect_np} pieces");
        assert_eq!(st[BCX_MROW_JOBS], 1, "{label}: BCX_MROW_JOBS");
        assert_eq!(st[BCX_MROW_SMALL_SKIP], 0, "{label}: BCX_MROW_SMALL_SKIP");
        assert_eq!(st[BCX_MROW_SAVED_BYTES], expect_rect, "{label}: rect_bytes");
        let mut rng = Rng(0x80e ^ lo ^ hi);
        let guest: Vec<u8> = (0..all.bytes).map(|_| rng.next() as u8).collect();
        let mut im_a = images(all, 11);
        let mut im_b = images(all, 11);
        simulate(all, va, &guest, &mut im_a, &orig);
        simulate(all, va, &guest, &mut im_b, &ex);
        assert!(im_a == im_b, "{label}: byte-identical");
    };

    // 1. Two pieces, 32 KiB (128x64 BC8: pitch 4 = 16 KiB per row, 2 rows).
    let a12_32k = bc_all_l(21, 3, 12, 128, 64, 1, 1);
    check_split(&a12_32k, 8 << 10, 24 << 10, 2, 32 << 10, "l12 np=2 32 KiB");

    // 2. Two pieces, 64 KiB (256x64 BC8: pitch 8 = 32 KiB per row, 2 rows).
    let a12_64k = bc_all_l(21, 3, 12, 256, 64, 1, 1);
    check_split(&a12_64k, 16 << 10, 48 << 10, 2, 64 << 10, "l12 np=2 64 KiB");

    // 3. Three pieces, 96 KiB (256x128 BC8: pitch 8 = 32 KiB per row, 3 rows).
    let a12_96k = bc_all_l(21, 3, 12, 256, 128, 1, 1);
    check_split(&a12_96k, 20 << 10, 76 << 10, 3, 96 << 10, "l12 np=3 96 KiB");

    // 4. Three pieces, 128 KiB (as 3, over 4 rows: [20K, 108K)).
    check_split(&a12_96k, 20 << 10, 108 << 10, 3, 128 << 10, "l12 np=3 128 KiB");

    // 5. Two tiny pieces (256 B blocks, 1 KiB per row, 2 KiB in all): no extra blit, never skipped.
    let tiny = bc_all_l(1, 3, 8, 32, 16, 1, 1);
    check_split(&tiny, 256, 1536, 2, 2048, "l8 np=2 2 KiB never skipped");

    // 6. Exactly at the limit: 64x32 BC8 with 256 B blocks, 2 KiB per row, [256, 16K - 256): 3 pieces, 16 KiB, one job.
    let bound = bc_all_l(1, 3, 8, 64, 32, 1, 1);
    let mut st_b = [0u64; BCX_NSTATS];
    let ex_b = emit(&bound, va, 256, (16 << 10) - 256, true, &mut st_b);
    assert_eq!(ex_b.len(), 1, "np=3 at exact 16 KiB boundary collapses to 1 job");
    assert_eq!(st_b[BCX_MROW_JOBS], 0);
    assert_eq!(st_b[BCX_MROW_SMALL_SKIP], 1);
}
