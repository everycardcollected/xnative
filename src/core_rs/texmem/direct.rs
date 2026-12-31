//! direct.rs: where the blocks of a normal Metal texture lie in the heap memory behind it, so that one compute pass can write them
//! straight there, and which conversion jobs can be written that way. Metal does not document this order. It was learned with a
//! known pattern (tests/unit/test_direct_fill_gpu.m; tools/memory_runs/directfill), and it is looked at again at every start
//! (src/exec/xn_tm_direct_check.m). What is not known for sure is refused and keeps the copy command.
//!
//! The rule, for 4, 8 and 16 bytes a block (a texel of an uncompressed format):
//!   A full tile has 16 KiB: 64x64, 64x32 or 32x32 blocks. Inside a tile the bits of x and y take turns, x first; what is left over
//!   of the longer side goes on top. Tiles lie row by row, a row has as many as the level needs.
//!   A level whose short side, rounded up to a power of two, is under that of a full tile has a smaller one: each side cut to the
//!   level's, rounded up to a power of two.
//!   A texture with more than one level has room for all of them down to 1x1, also when it is made with fewer (seen in Metal's sizes).
//!   Levels lie one behind the other, each on 128 bytes. Slices lie one behind the other, on 128 bytes or on 16 KiB.
//!   UNEVEN: where a level of full tiles is not an even share of level 0 (tiles of level 0 not divisible by 2^level), more room is
//!   left behind it: a quarter of its tiles, or the tiles of the level after it. Both explain all that was seen.
//! What is left open (slices, uneven) is decided by the size Metal itself gives for the texture. A shape is taken only if exactly one
//! layout has that size, so a driver that lays out differently is noticed for every single shape.

pub const TILE: u64 = 16384;
pub const MAX_MIPS: usize = 15;
/// Rows of src/tex/tex_equations.inc, compared by tests/texmem/test_direct.cpp.
pub const EQUATIONS: u32 = 170;
pub const LINEAR: u32 = 255;

/// Why something keeps the copy. The numbers are those of include/xn_tm_direct.h.
#[repr(u32)]
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Refuse {
    /// Not a single-sampled 2D texture or 2D array.
    Kind = 1,
    /// A block size nobody has looked at (1 and 2 bytes).
    Block = 2,
    /// Metal may compress it: no block format, and made without view usage.
    Lossless = 3,
    Size = 4,
    /// Two layouts have the size Metal gives.
    Uneven = 5,
    /// No layout has it.
    MetalSize = 6,
    ToGuest = 7,
    /// The bytes do not come from guest memory.
    Source = 8,
    Volume = 9,
    Plane = 10,
    /// The job is not one of this texture.
    Job = 11,
    /// The place does not lie in its heap.
    Place = 12,
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct Shape {
    pub block_bytes: u32,
    /// Texels on each side of a block: 4, or 1.
    pub block_px: u32,
    pub width: u32, pub height: u32, pub mips: u32, pub slices: u32,
    /// 2D or 2D array, one sample, one plane.
    pub flat: u32,
    /// Metal is free to compress it without loss.
    pub lossless: u32,
    /// Metal's size of the same texture with one slice. The rounding of slices hides small differences in the size of all.
    pub slice_size: u64,
}
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct Level {
    /// From the start of a slice.
    pub at: u64,
    /// Size in blocks.
    pub w: u32, pub h: u32,
    /// Log2 of the blocks in a tile; tiles in a row.
    pub tw: u32, pub th: u32, pub pitch: u32, pub pad: u32,
}
#[repr(C)]
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Map {
    pub level: [Level; MAX_MIPS],
    /// From slice to slice; the whole texture.
    pub stride: u64, pub size: u64,
    pub mips: u32, pub slices: u32,
    /// Log2 of the bytes of a block.
    pub e: u32,
    pub block_px: u32,
}

/// GpuConvertJob of include/gpu_abi.h.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct Job { pub kernel: u32, pub texture: u32, pub level: u16, pub slice: u16, pub to_title: u16, pub src_kind: u16, pub va: u64, pub bytes: u64, pub param: [u32; 8] }
/// XnTmDirectItem, as the shader reads it. `title` and `heap` are GPU addresses; the caller sets them.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct Item {
    pub job: Job, pub title: u64, pub heap: u64,
    /// In the heap: the level (of this slice); the first and the end byte of the texture's place. The shader writes nothing outside.
    pub at: u32, pub lo: u32, pub hi: u32,
    pub pitch: u32, pub tile: u32, pub tg_end: u32, pub tg_w: u32, pub quad: u32,
}
const _: () = assert!(size_of::<Job>() == 64 && size_of::<Item>() == 112 && size_of::<Level>() == 32);

fn log2_up(v: u32) -> u32 { v.next_power_of_two().trailing_zeros() }
fn up(v: u64, to: u64) -> u64 { v.div_ceil(to) * to }

/// `quarter`: the first of the two explanations of uneven levels. Returns the map without its size, and whether a level is uneven.
fn lay(s: &Shape, quarter: bool, page_slices: bool) -> Map {
    let e = s.block_bytes.trailing_zeros();
    let (fw, fh) = ((15 - e) / 2, (14 - e) / 2);
    let mut m = Map { level: [Level::default(); MAX_MIPS], stride: 0, size: 0, mips: s.mips, slices: s.slices, e, block_px: s.block_px };
    let mut at = 0;
    let mut top = (0, 0);
    let room = if s.mips == 1 { 1 } else { s.width.max(s.height).ilog2() + 1 };
    for l in 0..room {
        let blocks = |v: u32| (v >> l).max(1).div_ceil(s.block_px);
        let (w, h) = (blocks(s.width), blocks(s.height));
        let (pw, ph) = (log2_up(w), log2_up(h));
        let full = pw >= fw && ph >= fh;
        let (tw, th) = if full { (fw, fh) } else { (pw.min(fw), ph.min(fh)) };
        // A level narrower or lower than a full tile has room for its power of two; the tiles behind the last are never used.
        let (nx, ny) = if w >= 1 << fw && h >= 1 << fh { (w.div_ceil(1 << tw), h.div_ceil(1 << th)) } else { (1 << (pw - tw), 1 << (ph - th)) };
        if l == 0 { top = (nx, ny); }
        if l < s.mips { m.level[l as usize] = Level { at, w, h, tw, th, pitch: nx, pad: 0 }; }
        let part = (1u32 << l) - 1;
        let uneven = full && (top.0 & part != 0 || top.1 & part != 0);
        let more = if !uneven { 0 } else if quarter { nx * ny / 4 } else { (nx / 2) * (ny / 2) };
        at = up(at + (u64::from(nx * ny + more) << (tw + th + e)), 128);
    }
    m.stride = if s.slices > 1 && page_slices { up(at, TILE) } else { at };
    m.size = m.stride * u64::from(s.slices);
    m
}

/// `metal_size`: heapTextureSizeAndAlignWithDescriptor(..).size of the descriptor the texture is made with.
pub fn map(s: &Shape, metal_size: u64) -> Result<Map, Refuse> {
    if s.flat == 0 { return Err(Refuse::Kind); }
    match (s.block_px, s.block_bytes) { (4, 8 | 16) | (1, 4 | 8 | 16) => {} _ => return Err(Refuse::Block) }
    if s.block_px == 1 && s.lossless != 0 { return Err(Refuse::Lossless); }
    let long = s.width.max(s.height);
    if s.width == 0 || s.height == 0 || long > 16384 || s.slices == 0 || s.slices > 2048 || s.mips == 0 || s.mips > MAX_MIPS as u32 || s.mips > long.ilog2() + 1 {
        return Err(Refuse::Size);
    }
    // Seen on the GPU: RGBA16Float 300x200 lies differently in its smallest levels. Not worth finding out.
    if s.block_px == 1 && !(s.width.is_power_of_two() && s.height.is_power_of_two()) { return Err(Refuse::Uneven); }
    let mut found: Option<Map> = None;
    for (quarter, page) in [(false, true), (true, true), (false, false), (true, false)] {
        let m = lay(s, quarter, page);
        if m.size != metal_size || found == Some(m) || (s.slices > 1 && lay(&Shape { slices: 1, ..*s }, quarter, page).size != s.slice_size) { continue; }
        if found.is_some() { return Err(Refuse::Uneven); }
        found = Some(m);
    }
    let m = found.ok_or(Refuse::MetalSize)?;
    if m.size > 1 << 31 { return Err(Refuse::Size); }
    Ok(m)
}

impl Map {
    /// Where a block is, from the start of the texture's place. x and y in blocks of the level.
    pub fn at(&self, mip: u32, slice: u32, x: u32, y: u32) -> u64 {
        let l = &self.level[mip as usize];
        let n = l.tw.min(l.th);
        let (ix, iy) = (x & ((1 << l.tw) - 1), y & ((1 << l.th) - 1));
        let mut inside = ((ix >> n) | (iy >> n)) << (2 * n);
        for i in 0..n { inside |= (ix >> i & 1) << (2 * i) | (iy >> i & 1) << (2 * i + 1); }
        let tile = u64::from(y >> l.th) * u64::from(l.pitch) + u64::from(x >> l.tw);
        u64::from(slice) * self.stride + l.at + (((tile << (l.tw + l.th)) + u64::from(inside)) << self.e)
    }

    /// The item for one job. `place`: where the texture starts in its heap of `heap_bytes`. `groups`: threadgroups of the items before.
    pub fn item(&self, job: &Job, place: u64, heap_bytes: u64, groups: u32) -> Result<Item, Refuse> {
        let p = &job.param;
        if job.to_title != 0 { return Err(Refuse::ToGuest); }
        if job.src_kind != 0 { return Err(Refuse::Source); }
        if p[5] & 8 != 0 { return Err(Refuse::Volume); }
        if p[5] & 6 != 0 { return Err(Refuse::Plane); }
        let (x, y, w, h) = (p[6] & 0xffff, p[6] >> 16, p[7] & 0xffff, p[7] >> 16);
        let eq = p[0] & 255;
        if job.kernel != self.e || (p[5] & 16 != 0) != (self.block_px == 4) || u32::from(job.level) >= self.mips || u32::from(job.slice) >= self.slices
            || (eq != LINEAR && eq >= EQUATIONS) || w == 0 || h == 0 { return Err(Refuse::Job); }
        let l = &self.level[usize::from(job.level)];
        if x + w > l.w || y + h > l.h { return Err(Refuse::Job); }
        let end = place.checked_add(self.size).ok_or(Refuse::Place)?;
        if end > heap_bytes || end > u64::from(u32::MAX) || place % 128 != 0 { return Err(Refuse::Place); }
        // As execUploadQuad: groups of 16x16 blocks where they all lie in one block of the guest's tiling.
        let quad = u32::from(p[5] & 16 != 0 && eq != LINEAR && (p[0] >> 13) & 31 >= 4 && (p[0] >> 18) & 15 >= 4 && (p[2] | p[6] | p[7]) & 0x000f_000f == 0);
        let side = 8 << quad;
        let tg_w = w.div_ceil(side);
        let tg_end = groups.checked_add(tg_w * h.div_ceil(side)).ok_or(Refuse::Job)?;
        Ok(Item { job: *job, title: 0, heap: 0, at: (place + u64::from(job.slice) * self.stride + l.at) as u32, lo: place as u32, hi: end as u32,
                  pitch: l.pitch, tile: l.tw | l.th << 8, tg_end, tg_w, quad })
    }
}
