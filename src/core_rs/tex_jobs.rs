// Tiled texture layout, RDNA2 swizzle equations, conversion jobs, used-extent masks and the tiles of sparse BC textures.

use super::coherence::{CohMark, Coherence, PartState, Representation, Stor, StorId, MEM_NONE, MEM_PAGE, PART_BYTES, UNDRAWN_ACTIVATED, UNDRAWN_IN_BATCH};

/// Flags of `widen_upload_ranges` (XN_COH_WIDEN_* in include/xn_ra.h).
pub const CONV_WIDEN_BOTH: u32 = 1;
pub const CONV_WIDEN_LEVEL: u32 = 2;
/// A partial range of a read-only storage grows to the nearest set of exact BC pieces (`bc_exact_pieces`), to whole
/// layout blocks of one row, or to whole block rows, if every added byte is mapped `Both` (`bytes_all_both`) and at most
/// `CONV_BLOCK_WIDEN_MAX` bytes are added.
pub const CONV_WIDEN_BLOCK: u32 = 4;
pub const CONV_BLOCK_WIDEN_MAX: u64 = 64 << 10;
/// What `block_widen_range` grew to (BCX_BW_VIA_*).
const BW_SNAP_EXACT: u32 = 1;
const BW_SNAP_BLOCK: u32 = 2;
const BW_SNAP_ROWS: u32 = 4;
/// Largest all-`Both` gap across which WIDEN_BOTH joins two ranges. Uploading `Both` bytes again only saves a job, and at
/// 128 KiB (8 parts) one more job costs about what the bytes do. Without a limit, two dirty parts at both ends of a large
/// level would convert megabytes of unchanged texels.
pub const CONV_WIDEN_GAP_MAX: u64 = 128 << 10;
/// Most `Both` bytes that `CONV_WIDEN_LEVEL` may add when it grows a range of >= 50% to the whole level.
pub const CONV_WIDEN_LEVEL_MAX_EXTRA: u64 = 256 << 10;
/// Preserve bytes that `bc_mrow_pieces` must save per extra blit. An unsplit partial job is 2 blits (preserve and
/// upload), so `np` pieces are `np - 2` extra blits and two pieces are always worth it.
pub const BCX_MROW_MIN_PRESERVE_PER_JOB: u64 = 16 << 10;
/// Indices of `Coherence::conv_widen`: merges across `Both`, whole-level promotions, jobs of batches in which anything
/// was widened, range bytes of those batches before and after, merges refused by `CONV_WIDEN_GAP_MAX`.
pub const CONV_WIDEN_MERGES: usize = 0;
pub const CONV_WIDEN_PROMOS: usize = 1;
pub const CONV_WIDEN_BATCH_JOBS: usize = 2;
pub const CONV_WIDEN_EXACT_BYTES: usize = 3;
pub const CONV_WIDEN_WIDE_BYTES: usize = 4;
pub const CONV_WIDEN_GAP_REFUSED: usize = 5;
pub const CONV_WIDEN_NSTATS: usize = 6;

/// Layout summary from C's `TexAll`, `TexDesc` and `family`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohLayout {
    pub va: u64,
    pub bytes: u64,
    pub mode: u32,
    pub planes: u8,
    pub nmeta: u8,
    pub family: u8,
    pub plane0_e: u8,
    pub plane0_block: u8,
    pub plane_at: [u64; 2],
    pub plane_bytes: [u64; 2],
    pub meta_at: [u64; 2],
    pub meta_bytes: [u64; 2],
    pub dim: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub levels: u32,
    pub slices: u32,
    pub format: u32,
}

impl CohLayout {
    /// As `same()` in tex_store.c: Metal can view one texture as the other.
    #[inline]
    pub fn same(&self, o: &CohLayout) -> bool {
        self.va == o.va
            && self.mode == o.mode
            && self.bytes == o.bytes
            && self.nmeta == o.nmeta
            && self.planes == o.planes
            && self.plane_at[0] == o.plane_at[0]
            && self.plane0_e == o.plane0_e
            && self.plane0_block == o.plane0_block
            && self.family == o.family
            && self.dim == o.dim
            && self.width == o.width
            && self.height == o.height
            && self.depth == o.depth
            && self.levels == o.levels
            && self.slices == o.slices
    }

    /// Whether two placements have the same address, tiling, footprint, planes, element size and dimensions, and formats
    /// that are reinterpretations of each other (BC4 UNORM and SNORM, BC6H UF16 and SF16, R32 and D32, R16 and D16).
    #[inline]
    pub fn same_reinterpret_layout(&self, o: &CohLayout) -> bool {
        if !(self.va == o.va
            && self.mode == o.mode
            && self.bytes == o.bytes
            && self.nmeta == o.nmeta
            && self.planes == o.planes
            && self.plane_at == o.plane_at
            && self.plane_bytes == o.plane_bytes
            && self.meta_at == o.meta_at
            && self.meta_bytes == o.meta_bytes
            && self.plane0_e == o.plane0_e
            && self.plane0_block == o.plane0_block
            && self.dim == o.dim
            && self.width == o.width
            && self.height == o.height
            && self.depth == o.depth
            && self.levels == o.levels
            && self.slices == o.slices)
        {
            return false;
        }
        if self.family == o.family {
            return true;
        }
        matches!(
            (self.family, o.family),
            (4, 5) | (5, 4) | (6, 7) | (7, 6) | (8, 13) | (13, 8)
        ) || (self.plane0_block == 1 && (self.family == 0 || o.family == 0))
    }

    #[inline]
    pub fn diff_step(&self) -> usize {
        let shift = if self.planes > 1 { 0 } else { self.plane0_e.min(14) };
        1usize << shift
    }

    pub(super) fn holds_and_span(&self, slot_va: u64, part: usize) -> (PartState, u64, u64) {
        let p_lo = slot_va + (part as u64) * PART_BYTES;
        let p_hi = p_lo + PART_BYTES;
        let s_lo = self.va;
        let s_hi = self.va.saturating_add(self.bytes);
        if p_hi <= s_lo || p_lo >= s_hi { return (PartState::None, 0, 0); }
        let (lo, hi) = (p_lo.max(s_lo) - s_lo, p_hi.min(s_hi) - s_lo);
        for i in 0..(self.planes as usize).min(2) {
            let pa = self.plane_at[i];
            if lo < pa.saturating_add(self.plane_bytes[i]) && hi > pa {
                return (PartState::Cpu, lo, hi);
            }
        }
        for i in 0..(self.nmeta as usize).min(2) {
            let ma = self.meta_at[i];
            if lo < ma.saturating_add(self.meta_bytes[i]) && hi > ma {
                return (PartState::Meta, lo, hi);
            }
        }
        (PartState::None, lo, hi)
    }
}

const TEX_LINEAR: u32 = 255;
const TEX_EQ_COUNT: usize = 170;

#[derive(Copy, Clone)]
struct TexEq {
    mode: u8,
    d3: u8,
    samples: u8,
    e: u8,
    ax: [u32; 12],
    ay: [u32; 12],
    az: [u32; 8],
}

impl TexEq {
    const fn zero() -> Self {
        Self {
            mode: 0,
            d3: 0,
            samples: 0,
            e: 0,
            ax: [0; 12],
            ay: [0; 12],
            az: [0; 8],
        }
    }
}

const fn parse_u32_at(b: &[u8], mut i: usize) -> (u32, usize) {
    while i < b.len() && (b[i] == b' ' || b[i] == b'\t') {
        i += 1;
    }
    let mut val = 0u32;
    if i + 1 < b.len() && b[i] == b'0' && (b[i + 1] == b'x' || b[i + 1] == b'X') {
        i += 2;
        while i < b.len() {
            let c = b[i];
            let d = if c >= b'0' && c <= b'9' {
                (c - b'0') as u32
            } else if c >= b'a' && c <= b'f' {
                (c - b'a' + 10) as u32
            } else if c >= b'A' && c <= b'F' {
                (c - b'A' + 10) as u32
            } else {
                break;
            };
            val = (val << 4) | d;
            i += 1;
        }
    } else {
        while i < b.len() && b[i] >= b'0' && b[i] <= b'9' {
            val = val * 10 + (b[i] - b'0') as u32;
            i += 1;
        }
    }
    (val, i)
}

const fn parse_brace_arr<const N: usize>(b: &[u8], mut i: usize) -> ([u32; N], usize) {
    while i < b.len() && b[i] != b'{' {
        i += 1;
    }
    assert!(i < b.len() && b[i] == b'{');
    i += 1;
    let mut out = [0u32; N];
    let mut k = 0usize;
    while i < b.len() && b[i] != b'}' {
        let (v, ni) = parse_u32_at(b, i);
        assert!(k < N);
        out[k] = v;
        k += 1;
        i = ni;
        while i < b.len() && (b[i] == b' ' || b[i] == b'\t' || b[i] == b',') {
            i += 1;
        }
    }
    assert!(i < b.len() && b[i] == b'}');
    (out, i + 1)
}

const fn parse_tex_equations(src: &str) -> [TexEq; TEX_EQ_COUNT] {
    let b = src.as_bytes();
    let mut eqs = [TexEq::zero(); TEX_EQ_COUNT];
    let mut count = 0usize;
    let mut i = 0usize;
    while i < b.len() {
        if i + 2 < b.len() && b[i] == b'E' && b[i + 1] == b'Q' && b[i + 2] == b'(' {
            i += 3;
            let (mode, ni) = parse_u32_at(b, i);
            i = ni;
            if i < b.len() && b[i] == b',' {
                i += 1;
            }
            let (d3, ni) = parse_u32_at(b, i);
            i = ni;
            if i < b.len() && b[i] == b',' {
                i += 1;
            }
            let (samples, ni) = parse_u32_at(b, i);
            i = ni;
            if i < b.len() && b[i] == b',' {
                i += 1;
            }
            let (e, ni) = parse_u32_at(b, i);
            i = ni;
            let (ax, ni) = parse_brace_arr::<12>(b, i);
            let (ay, ni) = parse_brace_arr::<12>(b, ni);
            let (az, ni) = parse_brace_arr::<8>(b, ni);
            i = ni;
            assert!(count < TEX_EQ_COUNT);
            eqs[count] = TexEq {
                mode: mode as u8,
                d3: d3 as u8,
                samples: samples as u8,
                e: e as u8,
                ax,
                ay,
                az,
            };
            count += 1;
        }
        while i < b.len() && b[i] != b'\n' {
            i += 1;
        }
        if i < b.len() && b[i] == b'\n' {
            i += 1;
        }
    }
    assert!(count == TEX_EQ_COUNT);
    eqs
}

/// The tiling equations, parsed at compile time from `src/tex/tex_equations.inc`, which `src/tex/tex_layout.c` uses too.
const TEX_EQUATIONS: [TexEq; TEX_EQ_COUNT] =
    parse_tex_equations(include_str!("../tex/tex_equations.inc"));

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohTexLevel {
    pub base: u64,
    pub bytes: u64,
    pub pitch: u32,
    pub tx: u32,
    pub ty: u32,
    pub w: u32,
    pub h: u32,
    pub d: u32,
    pub row: u32,
    pub in_tail: u32,
    pub tail_bytes: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohTexPlane {
    pub at: u64,
    pub slab: u64,
    pub bytes: u64,
    pub eq: u32,
    pub e: u32,
    pub log2: u32,
    pub bw: u32,
    pub bh: u32,
    pub bd: u32,
    pub block: u32,
    pub tail: u32,
    pub levels: u32,
    pub slabs: u32,
    pub level: [CohTexLevel; 15],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohTexAll {
    pub plane: [CohTexPlane; 2],
    pub planes: u32,
    pub mode: u32,
    pub d3: u32,
    pub nmeta: u32,
    pub bytes: u64,
    pub align: u64,
    pub meta_at: [u64; 2],
    pub meta_bytes: [u64; 2],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohConvertJob {
    pub kernel: u32,
    pub texture: u32,
    pub level: u16,
    pub slice: u16,
    pub to_title: u16,
    /// `GpuConvertJob.src_kind` of gpu_abi.h; 0 = guest memory, as in every job built here.
    pub src_kind: u16,
    pub va: u64,
    pub bytes: u64,
    pub param: [u32; 8],
}

// Exact rectangles for partial BC uploads.
//
// The rectangle of a partial upload job is the bounding box of the layout blocks its bytes touch. An aligned 16 KiB quarter
// of a 64 KiB block would get the whole block's rectangle with `whole = 0`: a 64 KiB preserve blit, 4x the conversion
// threadgroups and a 64 KiB final blit.
//
// For the single-sample 2D BC equations of modes 9, 10, 17, 18, 25, 26 (64 KiB blocks) and 31 (512 KiB blocks, SW_VAR_R_X)
// each of the top address bits in a block belongs to exactly one in-block coordinate bit, a top bit of x or y, and no other
// in-block term and no z term touches it (`bc_exact_map_of` proves this per equation row and piece size). The coordinate bits
// outside the block XOR a constant (`BcExactMap::block_xor`) into every address of the block. So the elements of an aligned
// 2^j-byte piece are those whose owner bits equal the piece's offset bits XOR that constant: one exact rectangle, at every
// slice and block position. Sizes: 16 and 32 KiB for the 64 KiB families; for mode 31, 64 to 256 KiB with BC8 and 128 and
// 256 KiB with BC16.
//
// `bc_exact_pieces` splits a range into such pieces (runs of full blocks in one row, and pieces of blocks), each with
// `whole = 1` and `CONV_P5_LBLOCK`, or refuses, and then the original job stands.

/// `param[5]` bit of an exact piece (XN_CONV_P5_LBLOCK in include/xn_ra.h). For sparse residency it counts as the uncut
/// job: the rectangle of the enclosing layout blocks, partly written (execUploadSparseRect in src/exec/exec_upload.h).
/// Exec merges such a piece only with its like.
pub const CONV_P5_LBLOCK: u32 = 32;
/// `param[5]` bit of a multi-row job's partial row (XN_CONV_P5_LROW in include/xn_ra.h; always with `CONV_P5_LBLOCK`).
/// `execUploadSparseRect` widens its sparse rectangle to the full width of the level, so the pieces of a split job map,
/// clear and mark exactly the rows of the original one. Exec merges such a piece only with its like.
pub const CONV_P5_LROW: u32 = 64;
// Bits of param[5]: 1 whole, 2 | 4 plane, 8 volume, 16 BC block, 32 LBLOCK, 64 LROW. None may overlap.
const _: () = assert!(CONV_P5_LROW & (1 | 2 | 4 | 8 | 16 | CONV_P5_LBLOCK) == 0 && CONV_P5_LROW.is_power_of_two());
/// Modes with exact pieces; `bc_exact_map_of` still checks each equation row.
pub const BC_EXACT_MODES: [u32; 7] = [9, 10, 17, 18, 25, 26, 31];
/// Smallest piece of a block considered (16 KiB): smaller ones are not one rectangle in any of these modes.
const BCX_PIECE_MIN_LOG2: u32 = 14;
/// Most exact pieces per job and slice; with more the original job stands.
pub const BCX_MAX_PIECES: usize = 16;

/// Indices of `Coherence::bc_exact_stats` ([BC_EXACT]).
pub const BCX_EXACT_16K: usize = 0;      // exact 16 KiB pieces emitted (64 KiB families' quarters)
pub const BCX_EXACT_32K: usize = 1;      // exact 32 KiB pieces emitted (64 KiB families' halves)
pub const BCX_BLOCK_WIDENED: usize = 2;  // ranges widened by CONV_WIDEN_BLOCK
pub const BCX_BLOCK_WIDEN_BYTES: usize = 3; // Both bytes those widenings added
pub const BCX_PRESERVE_SAVED_JOBS: usize = 4; // partial jobs replaced by exact pieces (one preserve each)
pub const BCX_PRESERVE_SAVED_BYTES: usize = 5; // their rectangle bytes (the preserve blit not done)
pub const BCX_SCRATCH_SAVED_BYTES: usize = 6; // their rectangle bytes minus the pieces' rectangle bytes
pub const BCX_PARTIAL_STILL: usize = 7;  // partial (preserving) upload jobs still emitted
pub const BCX_PARTIAL_GUEST_BYTES: usize = 8; // their guest bytes
pub const BCX_PARTIAL_RECT_BYTES: usize = 9;  // their rectangle bytes (preserved and blitted)
pub const BCX_MODE27_PARTIAL: usize = 10; // of them, mode 27
pub const BCX_EXACT_PIECES: usize = 11;   // jobs emitted as exact pieces (sub-block pieces and full-block runs)
pub const BCX_REFUSED: usize = 12;        // eligible-family partial jobs the decomposition refused
/// Every BCX_PARTIAL_STILL job by the first reason that fails (`bc_miss_reason`, BCM_*): counts at BCX_MISS + r,
/// rectangle bytes at BCX_MISS_RECT + r ([BC_EXACT_MISS]).
pub const BCX_MISS: usize = 13;
pub const BCX_MISS_RECT: usize = 23;
/// CONV_WIDEN_BLOCK per range: ranges examined, then one outcome each. Widened (BCX_BLOCK_WIDENED), or refused: storage
/// not widenable (writable, removed, no layout), only mip tail or linear pieces, already whole or exact, no shape to grow
/// to, an added byte not `Both`, over CONV_BLOCK_WIDEN_MAX, overlapping a neighbouring range.
pub const BCX_BW_RANGES: usize = 33;
pub const BCX_BW_NOT_OK: usize = 34;
pub const BCX_BW_TAIL: usize = 35;
pub const BCX_BW_ALREADY_WHOLE: usize = 36;
pub const BCX_BW_NO_SHAPE: usize = 37;
pub const BCX_BW_NOT_BOTH: usize = 38;
pub const BCX_BW_OVER_BUDGET: usize = 39;
pub const BCX_BW_OVERLAP: usize = 40;
/// BCM_MODE_OTHER jobs by swizzle mode (min(mode, 31)): counts at BCX_MODE_CNT + m, rectangle bytes at BCX_MODE_RECT + m.
pub const BCX_MODE_CNT: usize = 41;
pub const BCX_MODE_RECT: usize = 73;
pub const BCX_MODE_BUCKETS: usize = 32;
/// BCX_PARTIAL_STILL jobs by source: from a CONV_WIDEN_BLOCK batch, or from the diff merge of a CPU write
/// (`diff_merge_jobs`, `touch_readback_jobs`; never widened). The rest are plain `emit_jobs_batch` uploads.
pub const BCX_PARTIAL_VIA_BLOCK_WIDEN: usize = 105;
pub const BCX_PARTIAL_VIA_MERGE: usize = 106;
/// Exact 64, 128 and 256 KiB pieces of mode 31's 512 KiB blocks.
pub const BCX_EXACT_64K: usize = 107;
pub const BCX_EXACT_128K: usize = 108;
pub const BCX_EXACT_256K: usize = 109;
/// Every BCX_PARTIAL_STILL job by layout block size (`bcx_log2_class`: 256 B, 4 KiB, 64 KiB, 512 KiB, other): counts at
/// BCX_L_CNT + c, rectangle bytes at BCX_L_RECT + c, jobs over more than one block row at BCX_L_MROW + c.
pub const BCX_L_CNT: usize = 110;
pub const BCX_L_RECT: usize = 115;
pub const BCX_L_MROW: usize = 120;
pub const BCX_L_CLASSES: usize = 5;
/// Ranges widened by CONV_WIDEN_BLOCK, by what they grew to (one range may count in several): exact piece, whole blocks
/// of one row, whole rows.
pub const BCX_BW_VIA_EXACT: usize = 125;
pub const BCX_BW_VIA_BLOCK: usize = 126;
pub const BCX_BW_VIA_ROWS: usize = 127;
/// Partial jobs over several block rows that were replaced by exact pieces, those pieces, the rectangle bytes of the
/// replaced jobs, and the jobs `bc_mrow_pieces` refused.
pub const BCX_MROW_JOBS: usize = 128;
pub const BCX_MROW_PIECES: usize = 129;
pub const BCX_MROW_SAVED_BYTES: usize = 130;
pub const BCX_MROW_REFUSED: usize = 131;
/// Multi-row splits not worth it (`BCX_MROW_MIN_PRESERVE_PER_JOB`); level promotions refused by
/// `CONV_WIDEN_LEVEL_MAX_EXTRA`.
pub const BCX_MROW_SMALL_SKIP: usize = 132;
pub const BCX_LEVEL_CAP_REFUSED: usize = 133;
pub const BCX_NSTATS: usize = 136;   // XN_BCX_NSTATS in include/xn_ra.h

/// Values of `bc_miss_reason`, in the order of the checks.
pub const BCM_TAIL: usize = 0;       // mip-tail level
pub const BCM_NON_BC: usize = 1;     // not a 4x4 BC element (block != 4 or element not 8 / 16 bytes)
pub const BCM_D3: usize = 2;         // 3D layout, 3D block depth or multi-plane
pub const BCM_LINEAR: usize = 3;     // linear (TEX_LINEAR) layout
pub const BCM_LOG2_NE16: usize = 4;  // layout block neither 64 KiB nor 512 KiB (256 B / 4 KiB / 256 KiB); see BCX_L_*
pub const BCM_MODE_OTHER: usize = 5; // swizzle mode outside BC_EXACT_MODES
pub const BCM_TX_TY: usize = 6;      // level with a tile offset (tx / ty)
pub const BCM_UNALIGNED: usize = 7;  // range not aligned to the smallest exact piece within its level
pub const BCM_MULTI_ROW: usize = 8;  // range crosses a block row
pub const BCM_OTHER: usize = 9;      // eligible shape refused: dead piece, unprovable equation, too many pieces, ...
pub const BCM_N: usize = 10;

/// BCX_L_* class of a layout block's log2: 8, 12, 16, 19, other.
pub fn bcx_log2_class(log2: u32) -> usize {
    match log2 { 8 => 0, 12 => 1, 16 => 2, 19 => 3, _ => 4 }
}

/// How many x and y equation terms both `tex_in_block` and the kernel tex_convert_batch (swiz_xy_hi in tex_layout.c) read
/// for this block size. Above log2 16, in_block reads y term 11 and the kernel does not, so a row with a nonzero term
/// there or beyond is refused.
fn bcx_terms_read(log2: u32) -> (usize, usize) {
    if log2 <= 8 { (4, 4) } else if log2 <= 12 { (8, 8) } else if log2 <= 16 { (9, 9) } else { (12, 11) }
}

/// What was proven for an equation row (see the comment on exact rectangles above). `own[k - 14]` is the (axis 0 = x / 1
/// = y, bit) that owns address bit k. Bit (j - 14) of `sizes` is set when every aligned 2^j-byte piece of a block is one
/// rectangle: each address bit k in j..log2 is touched by one in-block x or y term, which owns no other such bit, and by
/// no z term, and the owners are the top in-block bits of their axes.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct BcExactMap {
    pub eq: u32,
    pub log2: u32,
    pub bw: u32,
    pub bh: u32,
    pub own: [(u8, u8); 6],
    pub sizes: u32,
    pub min_log2: u32,
}

/// None: no piece size provable, so never cropped.
pub fn bc_exact_map_of(eq: u32, e: u32, log2: u32, bw: u32, bh: u32) -> Option<BcExactMap> {
    let q = TEX_EQUATIONS.get(eq as usize)?;
    if q.d3 != 0 || q.samples != 0 || u32::from(q.e) != e || !(BCX_PIECE_MIN_LOG2 < log2 && log2 <= 20)
        || bw == 0 || bh == 0 || bw > 12 || bh > 12 || bw + bh + e != log2
    {
        return None;
    }
    let (nx, ny) = bcx_terms_read(log2);
    if q.ax[nx..].iter().chain(q.ay[ny..].iter()).any(|&t| t != 0) { return None; }
    let lim = 1u32 << log2;
    if q.ax[..nx].iter().chain(q.ay[..ny].iter()).chain(q.az.iter()).any(|&t| t >= lim) { return None; }
    let zmask = q.az.iter().fold(0u32, |a, &t| a | t);
    // For each address bit k in 14..log2: how many in-block terms touch it, and the last one that did.
    let mut cnt = [0u8; 6];
    let mut own = [(0u8, 0u8); 6];
    let mut owned = [0u8; 2 * 12];   // per in-block (axis, bit): how many top address bits it touches
    for (axis, terms, dim) in [(0u8, &q.ax, bw), (1u8, &q.ay, bh)] {
        for i in 0..dim as usize {
            for k in BCX_PIECE_MIN_LOG2..log2 {
                if terms[i] & (1 << k) == 0 { continue; }
                let s = (k - BCX_PIECE_MIN_LOG2) as usize;
                cnt[s] += 1;
                own[s] = (axis, i as u8);
                owned[axis as usize * 12 + i] += 1;
            }
        }
    }
    let mut sizes = 0u32;
    for j in BCX_PIECE_MIN_LOG2..log2 {
        let mut ok = true;
        let mut bits = [0u32; 2];
        for k in j..log2 {
            let s = (k - BCX_PIECE_MIN_LOG2) as usize;
            let (a, b) = own[s];
            if cnt[s] != 1 || zmask & (1 << k) != 0 || owned[a as usize * 12 + b as usize] != 1 { ok = false; break; }
            bits[a as usize] |= 1 << b;
        }
        // The fixed coordinate bits of each axis must be exactly its top n in-block bits (else stripes, not a rect).
        for (axis, dim) in [(0usize, bw), (1usize, bh)] {
            let n = bits[axis].count_ones();
            if n > dim || bits[axis] != ((1u32 << n) - 1) << (dim - n) { ok = false; }
        }
        if ok { sizes |= 1 << (j - BCX_PIECE_MIN_LOG2); }
    }
    if sizes == 0 { return None; }
    Some(BcExactMap { eq, log2, bw, bh, own, sizes, min_log2: BCX_PIECE_MIN_LOG2 + sizes.trailing_zeros() })
}

impl BcExactMap {
    /// Is a 2^j-byte piece provably one rectangle?
    pub fn has_size(&self, j: u32) -> bool {
        (BCX_PIECE_MIN_LOG2..self.log2).contains(&j) && self.sizes & (1 << (j - BCX_PIECE_MIN_LOG2)) != 0
    }

    /// What the coordinate bits outside layout block (column `c`, row `r`) XOR into every address in that block, for a
    /// level with tx = ty = 0.
    pub fn block_xor(&self, c: u32, r: u32) -> u32 {
        let q = &TEX_EQUATIONS[self.eq as usize];
        let (nx, ny) = bcx_terms_read(self.log2);
        let mut v = 0u32;
        for i in self.bw as usize..nx {
            if (c >> (i - self.bw as usize)) & 1 != 0 { v ^= q.ax[i]; }
        }
        for i in self.bh as usize..ny {
            if (r >> (i - self.bh as usize)) & 1 != 0 { v ^= q.ay[i]; }
        }
        v
    }

    /// Block-local element rectangle `(x0, y0, x1, y1)` of the bytes `[off, off + 2^j)` (2^j-aligned) of layout block
    /// (`c`, `r`), or None when 2^j is not a proven size.
    pub fn piece_rect(&self, off: u64, j: u32, c: u32, r: u32) -> Option<(u32, u32, u32, u32)> {
        if !self.has_size(j) || off % (1u64 << j) != 0 || off >= 1u64 << self.log2 { return None; }
        let eff = (off as u32) ^ self.block_xor(c, r);
        let mut out = [0u32; 4];
        for axis in 0..2u8 {
            let dim = if axis == 0 { self.bw } else { self.bh };
            let (mut n, mut lo) = (0u32, 0u32);
            for k in j..self.log2 {
                let (a, b) = self.own[(k - BCX_PIECE_MIN_LOG2) as usize];
                if a != axis { continue; }
                n += 1;
                lo |= ((eff >> k) & 1) << b;
            }
            out[axis as usize] = lo;
            out[axis as usize + 2] = lo + (1 << (dim - n));
        }
        Some((out[0], out[1], out[2], out[3]))
    }
}

/// One exact piece of a partial upload: stor-relative bytes `[lo, hi)`, its level rectangle (elements, clipped to the
/// level) and kind (0 = full-block run, else log2 of the sub-block piece's bytes).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct BcExactPiece {
    pub lo: u64,
    pub hi: u64,
    pub x0: u32,
    pub y0: u32,
    pub x1: u32,
    pub y1: u32,
    pub kind: u8,
}

impl CohTexAll {
    /// The proof for level `k` of plane `n`, if that is a single-sample 2D BC level outside the mip tail.
    pub fn bc_exact_map(&self, n: usize, k: usize) -> Option<BcExactMap> {
        let p = self.plane.get(n)?;
        let v = p.level.get(k)?;
        if self.planes != 1 || self.d3 != 0 || p.bd != 0 || p.block != 4 || !(p.e == 3 || p.e == 4)
            || !(p.log2 == 16 || p.log2 == 19)
            || p.eq == TEX_LINEAR || k as u32 >= p.tail || k as u32 >= p.levels || v.pitch == 0 || v.tx != 0 || v.ty != 0
            || !BC_EXACT_MODES.contains(&self.mode) || TEX_EQUATIONS.get(p.eq as usize).map(|q| u32::from(q.mode)) != Some(self.mode)
        {
            return None;
        }
        bc_exact_map_of(p.eq, p.e, p.log2, p.bw, p.bh)
    }

    /// Why range `[l, h)` of plane `n`'s level `k` (level start `from`) is a partial job and not exact pieces (BCM_*).
    /// For the report only; the checks mirror `bc_exact_map` and `bc_exact_pieces` in order.
    pub fn bc_miss_reason(&self, n: usize, k: usize, from: u64, l: u64, h: u64) -> usize {
        let (Some(p), true) = (self.plane.get(n), k < 15) else { return BCM_OTHER };
        let v = &p.level[k];
        if k as u32 >= p.tail { return BCM_TAIL; }
        if p.block != 4 || !(p.e == 3 || p.e == 4) { return BCM_NON_BC; }
        if self.d3 != 0 || p.bd != 0 || self.planes != 1 { return BCM_D3; }
        if p.eq == TEX_LINEAR { return BCM_LINEAR; }
        if !(p.log2 == 16 || p.log2 == 19) {
            if self.bc_mrow_ok(n, k) && l >= from && h > l {
                let pitch = u64::from(v.pitch);
                if pitch > 0 && ((l - from) >> p.log2) / pitch != ((h - 1 - from) >> p.log2) / pitch {
                    return BCM_MULTI_ROW;
                }
            }
            return BCM_LOG2_NE16;
        }
        if !BC_EXACT_MODES.contains(&self.mode) { return BCM_MODE_OTHER; }
        if v.tx != 0 || v.ty != 0 { return BCM_TX_TY; }
        let Some(m) = self.bc_exact_map(n, k) else { return BCM_OTHER };
        let g = 1u64 << m.min_log2;
        if l < from || h <= l || (l - from) % g != 0 || (h - from) % g != 0 { return BCM_UNALIGNED; }
        let pitch = u64::from(v.pitch);
        if ((l - from) >> p.log2) / pitch != ((h - 1 - from) >> p.log2) / pitch { return BCM_MULTI_ROW; }
        BCM_OTHER
    }

    /// The exact pieces of range `[l, h)` in plane `n`'s level `k` (level start `from`): aligned to the smallest proven
    /// piece, one block row. A piece without a live element is dropped if another piece of its block is emitted; a block
    /// with a live element but no piece refuses, because its sparse residency would be lost. None: emit the original job.
    pub fn bc_exact_pieces(&self, n: usize, k: usize, from: u64, l: u64, h: u64) -> Option<([BcExactPiece; BCX_MAX_PIECES], usize)> {
        let m = self.bc_exact_map(n, k)?;
        let p = &self.plane[n];
        let v = &p.level[k];
        let lg = p.log2;
        let blk = 1u64 << lg;
        let g = 1u64 << m.min_log2;
        if l < from || h <= l || h > from + v.bytes || (l - from) % g != 0 || (h - from) % g != 0 {
            return None;
        }
        let pitch = u64::from(v.pitch);
        let (b0, b1) = ((l - from) >> lg, (h - 1 - from) >> lg);
        if b0 / pitch != b1 / pitch { return None; }   // one block row: the original rectangle is those blocks' union
        let r = (b0 / pitch) as u32;
        let (ry0, ry1) = (r << p.bh, ((r + 1) << p.bh).min(v.h));
        if ry0 >= ry1 { return None; }
        // A block (column) of this row holds a live element iff it starts inside the level.
        let live_col = |c: u32| (c << p.bw) < v.w;
        let mut out = [BcExactPiece { lo: 0, hi: 0, x0: 0, y0: 0, x1: 0, y1: 0, kind: 0 }; BCX_MAX_PIECES];
        let mut cnt = 0usize;
        // The block of the sub-block pieces being emitted, and whether one of them was live.
        let mut open: Option<(u64, bool)> = None;
        let mut a = l;
        while a < h {
            let rel = a - from;
            let b = rel >> lg;
            let c = (b % pitch) as u32;
            let blk_hi = from + ((b + 1) << lg);
            if let Some((ob, live)) = open {
                if ob != b {
                    if !live && live_col((ob % pitch) as u32) { return None; }
                    open = None;
                }
            }
            let piece = if rel % blk == 0 && h >= blk_hi {
                let e = from + (((h - from) >> lg) << lg);   // the full blocks [a, e) of this row
                let c_last = (((e - 1 - from) >> lg) % pitch) as u32;
                let (x0, x1) = (c << p.bw, ((c_last + 1) << p.bw).min(v.w));
                BcExactPiece { lo: a, hi: e, x0, y0: ry0, x1, y1: ry1, kind: 0 }
            } else {
                let off = rel & (blk - 1);
                let room = h.min(blk_hi) - a;
                let mut j = lg - 1;
                while j >= m.min_log2 && !(m.has_size(j) && off % (1u64 << j) == 0 && (1u64 << j) <= room) { j -= 1; }
                if j < m.min_log2 { return None; }
                let (lx0, ly0, lx1, ly1) = m.piece_rect(off, j, c, r)?;
                let (bx, by) = (c << p.bw, r << p.bh);
                if open.is_none() { open = Some((b, false)); }
                BcExactPiece {
                    lo: a, hi: a + (1u64 << j), x0: bx + lx0, y0: by + ly0, x1: (bx + lx1).min(v.w), y1: (by + ly1).min(v.h),
                    kind: j as u8,
                }
            };
            a = piece.hi;
            if piece.x0 >= piece.x1 || piece.y0 >= piece.y1 { continue; }   // no live element: nothing to write
            if let Some((ob, _)) = open { if piece.kind != 0 { open = Some((ob, true)); } }
            if cnt == out.len() { return None; }
            out[cnt] = piece;
            cnt += 1;
        }
        if let Some((ob, live)) = open {
            if !live && live_col((ob % pitch) as u32) { return None; }
        }
        if cnt == 0 { return None; }
        Some((out, cnt))
    }

    /// Whether level `k` of plane `n` can be cut into multi-row pieces: a single-sample 2D BC level outside the mip tail,
    /// without a tile offset, whose equation keeps every element in its layout block (each term the kernel or
    /// `tex_in_block` reads is < 2^log2, and bw + bh + e = log2). Then the bytes of whole blocks are exactly their
    /// elements, in any swizzle mode, and a run of whole blocks in a row is one exact rectangle.
    pub fn bc_mrow_ok(&self, n: usize, k: usize) -> bool {
        let (Some(p), true) = (self.plane.get(n), k < 15) else { return false };
        let v = &p.level[k];
        if self.planes != 1 || self.d3 != 0 || p.bd != 0 || p.block != 4 || !(p.e == 3 || p.e == 4)
            || !matches!(p.log2, 8 | 12 | 16 | 19) || p.eq == TEX_LINEAR || k as u32 >= p.tail || k as u32 >= p.levels
            || v.pitch == 0 || v.tx != 0 || v.ty != 0 || p.bw + p.bh + p.e != p.log2
        {
            return false;
        }
        let Some(q) = TEX_EQUATIONS.get(p.eq as usize) else { return false };
        if q.d3 != 0 || q.samples != 0 || u32::from(q.e) != p.e || u32::from(q.mode) != self.mode { return false; }
        let (nx, ny) = bcx_terms_read(p.log2);
        let ny = if p.log2 > 16 { 12 } else { ny };   // tex_in_block also reads y term 11 past 64 KiB
        let lim = 1u32 << p.log2;
        q.ax[..nx].iter().chain(q.ay[..ny].iter()).chain(q.az.iter()).all(|&t| t < lim)
    }

    /// One partial block row `[a, b)` of a multi-row range: a run of whole layout blocks if `a` and `b` are block-aligned
    /// (refused when it has no live element), else `bc_exact_pieces`. The pieces are appended to `out` and flagged in
    /// `lrow`.
    fn mrow_row_seg(&self, n: usize, k: usize, from: u64, a: u64, b: u64, out: &mut [BcExactPiece; BCX_MAX_PIECES],
                    cnt: &mut usize, lrow: &mut u32) -> Option<()> {
        let p = &self.plane[n];
        let v = &p.level[k];
        let lg = p.log2;
        let (blk, pitch) = (1u64 << lg, u64::from(v.pitch));
        let (ra, rb) = (a - from, b - from);
        let n0 = *cnt;
        if ra % blk == 0 && rb % blk == 0 {
            let r = ra / (pitch << lg);
            let (c0, c1) = ((ra >> lg) % pitch, ((rb - 1) >> lg) % pitch);
            let (x0, x1) = (c0 << p.bw, ((c1 + 1) << p.bw).min(u64::from(v.w)));
            let (y0, y1) = (r << p.bh, ((r + 1) << p.bh).min(u64::from(v.h)));
            if x0 >= x1 || y0 >= y1 || *cnt == BCX_MAX_PIECES { return None; }
            out[*cnt] = BcExactPiece { lo: a, hi: b, x0: x0 as u32, y0: y0 as u32, x1: x1 as u32, y1: y1 as u32, kind: 0 };
            *cnt += 1;
        } else {
            let (pc, np) = self.bc_exact_pieces(n, k, from, a, b)?;
            if *cnt + np > BCX_MAX_PIECES { return None; }
            out[*cnt..*cnt + np].copy_from_slice(&pc[..np]);
            *cnt += np;
        }
        for i in n0..*cnt { *lrow |= 1 << i; }
        Some(())
    }

    /// The exact pieces of a range `[l, h)` that spans block rows r0 < r1 without being whole rows. In byte order: the tail of the
    /// first row, the whole rows between as ONE piece, the head of the last row.
    ///
    /// Every piece is `whole = 1` + `CONV_P5_LBLOCK`, so nothing is preserved. Bit i of the returned mask marks piece i as a
    /// partial row (`CONV_P5_LROW`): its sparse rectangle covers the full row, so together the pieces have exactly the sparse
    /// rectangle of the original job. None, and the original job stands: a row without a live element, an unaligned row
    /// of a mode without exact pieces, or more than BCX_MAX_PIECES pieces.
    pub fn bc_mrow_pieces(&self, n: usize, k: usize, from: u64, l: u64, h: u64)
        -> Option<([BcExactPiece; BCX_MAX_PIECES], usize, u32)> {
        if !self.bc_mrow_ok(n, k) { return None; }
        let p = &self.plane[n];
        let v = &p.level[k];
        if l < from || h <= l || h > from + v.bytes { return None; }
        let rowb = u64::from(v.pitch) << p.log2;
        let (rl, rh) = (l - from, h - from);
        let (r0, r1) = (rl / rowb, (rh - 1) / rowb);
        let (head_whole, tail_whole) = (rl % rowb == 0, rh % rowb == 0);
        if r0 == r1 || (head_whole && tail_whole) { return None; }   // one row, or whole rows: not a multi-row partial
        let mut out = [BcExactPiece { lo: 0, hi: 0, x0: 0, y0: 0, x1: 0, y1: 0, kind: 0 }; BCX_MAX_PIECES];
        let (mut cnt, mut lrow) = (0usize, 0u32);
        let m0 = if head_whole { l } else { from + (r0 + 1) * rowb };
        let m1 = if tail_whole { h } else { from + r1 * rowb };
        if !head_whole { self.mrow_row_seg(n, k, from, l, m0, &mut out, &mut cnt, &mut lrow)?; }
        if m1 > m0 {
            let (q0, q1) = ((m0 - from) / rowb, (m1 - from) / rowb);
            let x1 = (u64::from(v.pitch) << p.bw).min(u64::from(v.w));
            let (y0, y1) = (q0 << p.bh, (q1 << p.bh).min(u64::from(v.h)));
            if x1 == 0 || y0 >= y1 || cnt == BCX_MAX_PIECES { return None; }
            out[cnt] = BcExactPiece { lo: m0, hi: m1, x0: 0, y0: y0 as u32, x1: x1 as u32, y1: y1 as u32, kind: 0 };
            cnt += 1;
        }
        if !tail_whole { self.mrow_row_seg(n, k, from, m1, h, &mut out, &mut cnt, &mut lrow)?; }
        Some((out, cnt, lrow))
    }

    /// As `texJobs()` and `twin_handle()` in `src/tex/tex_layout.c`.
    pub fn emit_jobs(
        &self,
        va: u64,
        handle: u32,
        stencil: u32,
        lo: u64,
        hi: u64,
        to_title: bool,
        out: &mut Vec<CohConvertJob>,
    ) {
        self.emit_jobs_ex(va, handle, stencil, lo, hi, to_title, None, false, out)
    }

    /// `emit_jobs`; with `bcx` (uploads only) a partial BC job is emitted as its exact pieces if there are any
    /// (`bc_exact_pieces`), and with `mrow` also as multi-row pieces (`bc_mrow_pieces`, if they save
    /// `BCX_MROW_MIN_PRESERVE_PER_JOB`). `bcx` (`BCX_*`) counts what happened.
    pub fn emit_jobs_ex(
        &self,
        va: u64,
        handle: u32,
        stencil: u32,
        lo: u64,
        hi: u64,
        to_title: bool,
        bcx: Option<&mut [u64; BCX_NSTATS]>,
        mrow: bool,
        out: &mut Vec<CohConvertJob>,
    ) {
        self.emit_jobs_ex_with_mrow_min(
            va,
            handle,
            stencil,
            lo,
            hi,
            to_title,
            bcx,
            mrow,
            BCX_MROW_MIN_PRESERVE_PER_JOB,
            out,
        )
    }

    pub fn emit_jobs_ex_with_mrow_min(
        &self,
        va: u64,
        handle: u32,
        stencil: u32,
        lo: u64,
        hi: u64,
        to_title: bool,
        mut bcx: Option<&mut [u64; BCX_NSTATS]>,
        mrow: bool,
        mrow_min_per_job: u64,
        out: &mut Vec<CohConvertJob>,
    ) {
        if to_title { bcx = None; }
        let nplanes = (self.planes as usize).min(2);
        let to_title_u16 = u16::from(to_title);
        for n in 0..nplanes {
            let p = &self.plane[n];
            if p.slab == 0 || hi <= p.at || lo >= p.at.saturating_add(p.bytes) {
                continue;
            }
            let first = if lo > p.at {
                (lo - p.at) / p.slab
            } else {
                0
            };
            let nlevels = (p.levels as usize).min(15);
            let tex_handle = if stencil != 0 && self.planes > 1 && n == 1 {
                stencil
            } else {
                handle
            };
            let p0 = p.eq
                | (p.log2.wrapping_shl(8))
                | (p.bw.wrapping_shl(13))
                | (p.bh.wrapping_shl(18))
                | (p.bd.wrapping_shl(22));
            let plane_flag = if self.planes > 1 { (n as u32) + 1 } else { 0 };
            let blk_flag = u32::from(p.block > 1);
            let p5_base = (plane_flag << 1) | (self.d3 << 3) | (blk_flag << 4);

            let mut s = first;
            while s < p.slabs as u64 && p.at.saturating_add(s.saturating_mul(p.slab)) < hi {
                let slab_at = p.at + s * p.slab;
                for k in 0..nlevels {
                    let v = &p.level[k];
                    let from = slab_at + v.base;
                    let l = lo.max(from);
                    let h = hi.min(from + v.bytes);
                    if l >= h {
                        continue;
                    }
                    let mut x0 = 0u32;
                    let mut y0 = 0u32;
                    let mut x1 = v.w;
                    let mut y1 = v.h;
                    let mut whole = u32::from(l == from && h == from + v.bytes);
                    let mut multi_row = false;   // spans block rows, not whole rows
                    let mut spans_rows = false;  // may be cut by bc_mrow_pieces (r0 != r1)
                    if (k as u32) < p.tail {
                        if v.pitch == 0 {
                            continue;
                        }
                        let pitch = v.pitch as u64;
                        let b0 = (l - from) >> p.log2;
                        let b1 = (h - 1 - from) >> p.log2;
                        let r0 = (b0 / pitch) as u32;
                        let r1 = (b1 / pitch) as u32;
                        y0 = r0.wrapping_shl(p.bh);
                        let ry1 = r1.wrapping_add(1).wrapping_shl(p.bh);
                        if ry1 < y1 {
                            y1 = ry1;
                        }
                        if r0 == r1 {
                            x0 = ((b0 % pitch) as u32).wrapping_shl(p.bw);
                            let rx1 = ((b1 % pitch) as u32).wrapping_add(1).wrapping_shl(p.bw);
                            if rx1 < x1 {
                                x1 = rx1;
                            }
                        }
                        if x0 >= x1 || y0 >= y1 {
                            continue;
                        }
                        let block_mask = 1u64.wrapping_shl(p.log2).wrapping_sub(1);
                        let aligned =
                            ((l - from) & block_mask) == 0 && ((h - from) & block_mask) == 0;
                        let full_rows = r0 == r1
                            || ((b0 % pitch) == 0 && (b1 % pitch) == pitch - 1);
                        if aligned && full_rows {
                            whole |= 1;
                        }
                        multi_row = r0 != r1 && !full_rows;
                        spans_rows = r0 != r1;
                    }
                    let z_start = (s as u32).wrapping_shl(p.bd);
                    let z_end = ((s as u32).wrapping_add(1).wrapping_shl(p.bd)).min(v.d);
                    let ebytes = 1u64 << p.e.min(7);
                    let rect_bytes = u64::from(x1 - x0) * u64::from(y1 - y0) * ebytes;
                    if whole == 0 {
                        if let Some(st) = bcx.as_deref_mut() {
                            let nz = u64::from(z_end.saturating_sub(z_start));
                            let mut lrow = 0u32;   // bit i: piece i is the partial row of a multi-row job
                            let mut is_mrow = false;
                            let mut pieces = self.bc_exact_pieces(n, k, from, l, h);
                            if pieces.is_none() && mrow && spans_rows {
                                match self.bc_mrow_pieces(n, k, from, l, h) {
                                    Some((pc, np, m)) => {
                                        // An unsplit partial job is 2 blits (preserve and upload), so np pieces are np -
                                        // 2 extra ones.
                                        if np > 2 && mrow_min_per_job > 0 && rect_bytes <= (np as u64 - 2) * mrow_min_per_job {
                                            st[BCX_MROW_SMALL_SKIP] += nz;
                                        } else {
                                            pieces = Some((pc, np));
                                            lrow = m;
                                            is_mrow = true;
                                        }
                                    }
                                    None => st[BCX_MROW_REFUSED] += nz,
                                }
                            }
                            if let Some((pc, np)) = pieces {
                                for z in z_start..z_end {
                                    let mut pieces_bytes = 0u64;
                                    for (i, pe) in pc[..np].iter().enumerate() {
                                        let lrow_bit = if (lrow >> i) & 1 != 0 { CONV_P5_LROW } else { 0 };
                                        let base = from.wrapping_sub(pe.lo);
                                        out.push(CohConvertJob {
                                            kernel: p.e,
                                            texture: tex_handle,
                                            level: k as u16,
                                            slice: z as u16,
                                            to_title: to_title_u16,
                                            src_kind: 0,
                                            va: va.wrapping_add(pe.lo),
                                            bytes: pe.hi - pe.lo,
                                            param: [
                                                p0,
                                                v.pitch,
                                                v.tx | (v.ty << 16),
                                                base as u32,
                                                (base >> 32) as u32,
                                                1 | CONV_P5_LBLOCK | lrow_bit | p5_base,
                                                pe.x0 | (pe.y0 << 16),
                                                (pe.x1 - pe.x0) | ((pe.y1 - pe.y0) << 16),
                                            ],
                                        });
                                        pieces_bytes += u64::from(pe.x1 - pe.x0) * u64::from(pe.y1 - pe.y0) * ebytes;
                                        match pe.kind {
                                            14 => st[BCX_EXACT_16K] += 1,
                                            15 => st[BCX_EXACT_32K] += 1,
                                            16 => st[BCX_EXACT_64K] += 1,
                                            17 => st[BCX_EXACT_128K] += 1,
                                            18 => st[BCX_EXACT_256K] += 1,
                                            _ => {}
                                        }
                                    }
                                    st[BCX_EXACT_PIECES] += np as u64;
                                    st[BCX_PRESERVE_SAVED_JOBS] += 1;
                                    st[BCX_PRESERVE_SAVED_BYTES] += rect_bytes;
                                    st[BCX_SCRATCH_SAVED_BYTES] += rect_bytes.saturating_sub(pieces_bytes);
                                    if is_mrow {
                                        st[BCX_MROW_JOBS] += 1;
                                        st[BCX_MROW_PIECES] += np as u64;
                                        st[BCX_MROW_SAVED_BYTES] += rect_bytes;
                                    }
                                }
                                continue;
                            }
                            if (k as u32) < p.tail && self.bc_exact_map(n, k).is_some() { st[BCX_REFUSED] += nz; }
                            st[BCX_PARTIAL_STILL] += nz;
                            st[BCX_PARTIAL_GUEST_BYTES] += nz * (h - l);
                            st[BCX_PARTIAL_RECT_BYTES] += nz * rect_bytes;
                            if self.mode == 27 { st[BCX_MODE27_PARTIAL] += nz; }
                            let why = self.bc_miss_reason(n, k, from, l, h);
                            st[BCX_MISS + why] += nz;
                            st[BCX_MISS_RECT + why] += nz * rect_bytes;
                            if why == BCM_MODE_OTHER {
                                let m = (self.mode as usize).min(BCX_MODE_BUCKETS - 1);
                                st[BCX_MODE_CNT + m] += nz;
                                st[BCX_MODE_RECT + m] += nz * rect_bytes;
                            }
                            let lc = bcx_log2_class(p.log2);
                            st[BCX_L_CNT + lc] += nz;
                            st[BCX_L_RECT + lc] += nz * rect_bytes;
                            if multi_row { st[BCX_L_MROW + lc] += nz; }
                        }
                    }
                    let base = from.wrapping_sub(l);
                    for z in z_start..z_end {
                        out.push(CohConvertJob {
                            kernel: p.e,
                            texture: tex_handle,
                            level: k as u16,
                            slice: z as u16,
                            to_title: to_title_u16,
                            src_kind: 0,
                            va: va.wrapping_add(l),
                            bytes: h - l,
                            param: [
                                p0,
                                v.pitch,
                                v.tx | (v.ty << 16),
                                base as u32,
                                (base >> 32) as u32,
                                whole | p5_base,
                                x0 | (y0 << 16),
                                (x1 - x0) | ((y1 - y0) << 16),
                            ],
                        });
                    }
                }
                s += 1;
            }
        }
    }
}

/// The `tex_equations.inc` row of (mode, 3D, log2 samples, log2 element bytes) (tex_layout.c plane(): `p->eq`).
pub fn tex_eq_index(mode: u32, d3: u32, samples: u32, e: u32) -> Option<u32> {
    TEX_EQUATIONS.iter().position(|q| {
        u32::from(q.mode) == mode && u32::from(q.d3) == d3 && u32::from(q.samples) == samples && u32::from(q.e) == e
    }).map(|i| i as u32)
}

/// As `in_block()` in `src/tex/tex_layout.c`: what the tests hold the jobs against.
#[cfg(test)]
pub(super) fn tex_in_block(p: &CohTexPlane, x: u32, y: u32, z: u32) -> u32 {
    if p.eq == TEX_LINEAR {
        return (x & ((1u32 << p.bw) - 1)) << p.e;
    }
    let Some(q) = TEX_EQUATIONS.get(p.eq as usize) else {
        return 0;
    };
    let mut v = 0u32;
    let nxy: usize = if p.log2 <= 8 {
        4
    } else if p.log2 <= 12 {
        8
    } else if p.log2 <= 16 {
        9
    } else {
        12
    };
    for i in 0..nxy {
        let m = 1u32 << i;
        if (x & m) != 0 {
            v ^= q.ax[i];
        }
        if (y & m) != 0 {
            v ^= q.ay[i];
        }
    }
    if z != 0 {
        for i in 0..8usize {
            if (z & (1u32 << i)) != 0 {
                v ^= q.az[i];
            }
        }
    }
    v
}

/// What a GPU write covers: the levels in `levels` (a bit each) of the slices `[slice, slice + slices)`. `levels` 0: all
/// levels, `slices` 0: all slices.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct CohArea { pub levels: u32, pub slice: u32, pub slices: u32 }

/// A texture, and what a command wrote of it (xn_ra.h XnCohWrote).
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct CohWrote { pub tex: u32, pub area: CohArea }

/// `a` as `st` has it. All zero: the whole storage, or it cannot be told, as in `area_ranges`.
pub(super) fn area_norm(st: &Stor, a: CohArea) -> CohArea {
    let l = &st.layout;
    if l.levels == 0 || l.levels > 15 { return CohArea::default(); }
    let (every, all) = ((1u32 << l.levels) - 1, l.slices.max(1));
    let levels = a.levels & every;
    let volume = l.depth > 1 || st.tex_all.as_deref().is_none_or(|t| t.d3 != 0);
    let (slice, slices) = if a.slices == 0 || volume { (0, 0) } else { (a.slice, a.slices.min(all.saturating_sub(a.slice))) };
    if a.levels != 0 && levels == 0 || a.slices != 0 && !volume && slices == 0 { return CohArea::default(); }
    CohArea { levels: if levels == every { 0 } else { levels }, slice, slices: if slices == all { 0 } else { slices } }
}
/// Level and slice of `j` lie in one of `areas` (from `area_norm`).
fn job_in(j: &CohConvertJob, areas: &[CohArea]) -> bool {
    areas.iter().any(|a| (a.levels == 0 || a.levels >> j.level & 1 != 0)
        && (a.slices == 0 || (a.slice..a.slice + a.slices).contains(&u32::from(j.slice))))
}
/// Of the jobs from `from` on, those in `areas` go.
fn drop_in(jobs: &mut Vec<CohConvertJob>, from: usize, areas: &[CohArea]) {
    if areas.is_empty() { return; }
    let rest = jobs.split_off(from);
    jobs.extend(rest.into_iter().filter(|j| !job_in(j, areas)));
}

/// The bytes of `areas` in `st`, relative to its start: sorted, disjoint. `None`: the whole storage, or it cannot be told.
/// Every plane counts (a depth target writes the stencil too), and so does the metadata. A volume's depths lie woven into
/// each other, so its slices always count as all. The levels of a mip tail share their block.
pub(super) fn area_ranges(st: &Stor, areas: &[CohArea]) -> Option<Vec<(u64, u64)>> {
    let ta = st.tex_all.as_deref()?;
    let mut out: Vec<(u64, u64)> = Vec::new();
    for a in areas {
        for p in ta.plane.iter().take((ta.planes as usize).min(2)) {
            if p.slab == 0 || p.slabs == 0 || p.levels == 0 || p.levels > 15 { return None; }
            let every = (1u32 << p.levels) - 1;
            let levels = if a.levels == 0 { every } else { a.levels & every };
            let volume = ta.d3 != 0 || p.bd != 0 || st.layout.depth > 1;
            let (first, end) = if a.slices == 0 || volume { (0, p.slabs) } else { (a.slice, a.slice.saturating_add(a.slices).min(p.slabs)) };
            if levels == 0 || first >= end || (levels == every && end - first == p.slabs) { return None; }
            for s in first..end {
                let slab = p.at + u64::from(s) * p.slab;
                if levels == every { out.push((slab, slab + p.slab)); continue; }
                for (k, v) in p.level.iter().enumerate().take(p.levels as usize) {
                    if levels >> k & 1 != 0 && v.bytes != 0 { out.push((slab + v.base, slab + v.base + v.bytes)); }
                }
            }
        }
    }
    if out.is_empty() { return None; }
    for m in 0..(ta.nmeta as usize).min(2) {
        if ta.meta_bytes[m] != 0 { out.push((ta.meta_at[m], ta.meta_at[m] + ta.meta_bytes[m])); }
    }
    out.sort_unstable();
    let mut n = 0;
    for i in 1..out.len() {
        if out[i].0 <= out[n].1 { out[n].1 = out[n].1.max(out[i].1); } else { n += 1; out[n] = out[i]; }
    }
    out.truncate(n + 1);
    Some(out)
}

/// Level `k` of `st` lies in the 16 KiB part at `part_va`.
pub(super) fn part_has_level(st: &Stor, part_va: u64, k: u32) -> bool {
    let Some(w) = area_ranges(st, &[CohArea { levels: 1 << k, slice: 0, slices: 0 }]) else { return true };
    w.iter().any(|&(lo, hi)| st.layout.va + lo < part_va + PART_BYTES && part_va < st.layout.va + hi)
}

/// Whether the page at `page_va` overlaps a mip level of `st` whose bit is set in `mip_mask`, or any metadata. True when
/// that can't be told: `mip_mask` is 0 or u32::MAX, or there is no layout.
pub(super) fn slot_overlaps_mip_mask(st: &Stor, page_va: u64, mip_mask: u32) -> bool {
    if mip_mask == 0 || mip_mask == u32::MAX {
        return true;
    }
    let Some(ta) = st.tex_all.as_deref() else {
        return true;
    };
    let page_end = page_va.saturating_add(MEM_PAGE);
    let base_va = st.layout.va;
    for mi in 0..(ta.nmeta as usize).min(2) {
        if ta.meta_bytes[mi] != 0 {
            let m_lo = base_va.saturating_add(ta.meta_at[mi]);
            let m_hi = m_lo.saturating_add(ta.meta_bytes[mi]);
            if m_lo < page_end && m_hi > page_va {
                return true;
            }
        }
    }
    let nplanes = (ta.planes as usize).min(2);
    for pi in 0..nplanes {
        let p = &ta.plane[pi];
        if p.slab == 0 || p.bytes == 0 || p.slabs == 0 {
            continue;
        }
        if p.levels > 15 {
            return true;
        }
        let p_va_lo = base_va.saturating_add(p.at);
        let p_va_hi = p_va_lo.saturating_add(p.bytes);
        if p_va_hi <= page_va || p_va_lo >= page_end {
            continue;
        }
        let first_slab = if page_va > p_va_lo {
            (page_va - p_va_lo) / p.slab
        } else {
            0
        };
        let nlevels = (p.levels as usize).min(15);
        let mut s = first_slab;
        while s < p.slabs as u64 {
            let slab_va = p_va_lo.saturating_add(s.saturating_mul(p.slab));
            if slab_va >= page_end {
                break;
            }
            for k in 0..nlevels {
                if (mip_mask & (1u32 << k)) == 0 {
                    continue;
                }
                let v = &p.level[k];
                if v.bytes == 0 || (s << p.bd) >= v.d as u64 {
                    continue;
                }
                let lvl_va = slab_va.saturating_add(v.base);
                let lvl_end = lvl_va.saturating_add(v.bytes);
                if lvl_va < page_end && lvl_end > page_va {
                    return true;
                }
            }
            s += 1;
        }
    }
    false
}

#[repr(C)]
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct CohRawCommitItem {
    pub stor_id: u32,
    pub slot_idx: u32,
    pub page: u32,
    pub part: u8,
    pub _pad: [u8; 3],
    pub write_gen: u64,
}

impl Coherence {
    /// The convert jobs of a texture over [lo_va, hi_va), of what `areas` covers (none: the whole texture).
    pub fn jobs_range_area(&mut self, tex_id: u32, areas: &[CohArea], lo_va: u64, hi_va: u64, to_title: bool) -> Vec<CohConvertJob> {
        let Some(sid) = self.stor_of_tex(tex_id) else { return Vec::new() };
        let Some((va, bytes)) = self.stor(sid).map(|st| (st.layout.va, st.layout.bytes)) else { return Vec::new() };
        let (lo, hi) = (lo_va.max(va).saturating_sub(va), hi_va.min(va.saturating_add(bytes)).saturating_sub(va));
        if lo >= hi { return Vec::new(); }
        let Some(within) = self.stor(sid).filter(|_| !areas.is_empty()).and_then(|st| area_ranges(st, areas)) else {
            return self.emit_jobs_batch(&[(sid, lo, hi)], to_title);
        };
        let ranges: Vec<_> = within.iter().map(|&(l, h)| (sid, l.max(lo), h.min(hi))).filter(|r| r.1 < r.2).collect();
        if to_title {
            let bytes = hi - lo - ranges.iter().map(|r| r.2 - r.1).sum::<u64>();
            if bytes != 0 { self.undrawn_add(UNDRAWN_IN_BATCH, sid, lo, bytes); }
        }
        if ranges.is_empty() { return Vec::new(); }
        self.emit_jobs_batch(&ranges, to_title)
    }

    /// Whether every 16 KiB part over bytes `[lo, hi)` of `st` is mapped and `Both` with no merge, conversion or mark in
    /// flight: then uploading these bytes again writes what the texture already holds.
    pub(super) fn bytes_all_both(st: &Stor, lo: u64, hi: u64) -> bool {
        if lo >= hi { return true; }
        let va = st.layout.va;
        let first_va = va & !(MEM_PAGE - 1);
        let mut at = (va + lo) & !(PART_BYTES - 1);
        let end = va + hi;
        while at < end {
            let si = ((at - first_va) / MEM_PAGE) as usize;
            let part = ((at % MEM_PAGE) / PART_BYTES) as usize;
            let Some(sl) = st.slots.get(si) else { return false };
            let bit = 1u8 << part;
            if sl.va != (at & !(MEM_PAGE - 1)) || sl.page.is_none() || sl.state[part] != PartState::Both
                || sl.merge[part] != 0 || sl.snap[part] != 0 || sl.jobs[part] != 0 || ((sl.busy | sl.marking) & bit) != 0
            {
                return false;
            }
            at += PART_BYTES;
        }
        true
    }

    /// Whether `st`'s upload ranges may be widened. Read-only textures only: a `Both` part of a writable one may have a
    /// GPU write in flight (marked only when its ticket ends), which the wider upload would overwrite.
    fn widen_ok(st: &Stor) -> bool { !st.writable && !st.removed && st.handle != 0 && st.tex_all.is_some() }

    /// Widens `ranges` (sorted by (stor, lo), disjoint). WIDEN_BOTH: two ranges of a storage merge when every part
    /// between them is mapped `Both`. WIDEN_LEVEL: a range over >= 50% of a (plane, slab, level) grows to all of it when
    /// the rest is mapped `Both`, which gives the detile kernel its fast `whole` path. Returns (merges, level
    /// promotions).
    pub fn widen_upload_ranges(&mut self, ranges: &mut Vec<(StorId, u64, u64)>, flags: u32) -> (u64, u64) {
        let (mut merges, mut promos, mut refused, mut level_cap_refused) = (0u64, 0u64, 0u64, 0u64);
        if ranges.is_empty() { return (0, 0); }
        let range_bytes = |r: &[(StorId, u64, u64)]| r.iter().map(|&(_, lo, hi)| hi.saturating_sub(lo)).sum::<u64>();
        let before = range_bytes(ranges);
        if flags & CONV_WIDEN_LEVEL != 0 {
            let mut ext: Vec<(StorId, u64, u64)> = Vec::new();
            for &(sid, lo, hi) in ranges.iter() {
                let Some(st) = self.stor(sid).filter(|st| Self::widen_ok(st)) else { continue };
                let all = st.tex_all.as_ref().unwrap();
                for n in 0..(all.planes as usize).min(2) {
                    let p = &all.plane[n];
                    if p.slab == 0 || hi <= p.at || lo >= p.at.saturating_add(p.bytes) { continue; }
                    let first = if lo > p.at { (lo - p.at) / p.slab } else { 0 };
                    let mut sl = first;
                    while sl < p.slabs as u64 && p.at.saturating_add(sl.saturating_mul(p.slab)) < hi {
                        let slab_at = p.at + sl * p.slab;
                        for k in 0..(p.levels as usize).min(15) {
                            let v = &p.level[k];
                            let (from, to) = (slab_at + v.base, slab_at + v.base + v.bytes);
                            let (l, h) = (lo.max(from), hi.min(to));
                            if l >= h || (l == from && h == to) || (h - l).saturating_mul(2) < v.bytes { continue; }
                            if v.bytes.saturating_sub(h - l) > CONV_WIDEN_LEVEL_MAX_EXTRA {
                                level_cap_refused += 1;
                                continue;
                            }
                            if Self::bytes_all_both(st, from, l) && Self::bytes_all_both(st, h, to) {
                                ext.push((sid, from, to));
                                promos += 1;
                            }
                        }
                        sl += 1;
                    }
                }
            }
            if !ext.is_empty() {
                ranges.extend(ext);
                ranges.sort_unstable_by_key(|&(s, lo, hi)| (s.0, lo, hi));
                let mut w = 0usize;
                for i in 1..ranges.len() {
                    if ranges[i].0 == ranges[w].0 && ranges[i].1 <= ranges[w].2 {
                        if ranges[i].2 > ranges[w].2 { ranges[w].2 = ranges[i].2; }
                    } else {
                        w += 1;
                        ranges[w] = ranges[i];
                    }
                }
                ranges.truncate(w + 1);
            }
        }
        if flags & CONV_WIDEN_BOTH != 0 && ranges.len() > 1 {
            let mut w = 0usize;
            for i in 1..ranges.len() {
                let (sid, lo, hi) = ranges[i];
                let near = lo.saturating_sub(ranges[w].2) <= CONV_WIDEN_GAP_MAX;
                let join = ranges[w].0 == sid && lo >= ranges[w].2
                    && self.stor(sid).is_some_and(|st| Self::widen_ok(st) && Self::bytes_all_both(st, ranges[w].2, lo));
                if join && !near { refused += 1; }
                let join = join && near;
                if join {
                    ranges[w].2 = ranges[w].2.max(hi);
                    merges += 1;
                } else {
                    w += 1;
                    ranges[w] = ranges[i];
                }
            }
            ranges.truncate(w + 1);
        }
        let mut blocks = 0u64;
        if flags & CONV_WIDEN_BLOCK != 0 {
            for i in 0..ranges.len() {
                let (sid, lo, hi) = ranges[i];
                self.bc_exact_stats[BCX_BW_RANGES] += 1;
                // One BCX_BW_* outcome per range examined, or BCX_BLOCK_WIDENED.
                let got = match self.stor(sid).filter(|st| Self::widen_ok(st)) {
                    None => Err(BCX_BW_NOT_OK),
                    Some(st) => Self::block_widen_range(st, lo, hi),
                };
                let (nlo, nhi, via) = match got {
                    Ok(r) => r,
                    Err(why) => { self.bc_exact_stats[why] += 1; continue; }
                };
                let added = (lo - nlo) + (nhi - hi);
                if added == 0 || added > CONV_BLOCK_WIDEN_MAX {
                    self.bc_exact_stats[if added == 0 { BCX_BW_ALREADY_WHOLE } else { BCX_BW_OVER_BUDGET }] += 1;
                    continue;
                }
                // Ranges stay sorted and disjoint; adjacent ones are not joined here.
                if (i > 0 && ranges[i - 1].0 == sid && ranges[i - 1].2 > nlo)
                    || (i + 1 < ranges.len() && ranges[i + 1].0 == sid && ranges[i + 1].1 < nhi)
                {
                    self.bc_exact_stats[BCX_BW_OVERLAP] += 1;
                    continue;
                }
                ranges[i] = (sid, nlo, nhi);
                blocks += 1;
                self.bc_exact_stats[BCX_BLOCK_WIDENED] += 1;
                self.bc_exact_stats[BCX_BLOCK_WIDEN_BYTES] += added;
                for (bit, at) in [(BW_SNAP_EXACT, BCX_BW_VIA_EXACT), (BW_SNAP_BLOCK, BCX_BW_VIA_BLOCK), (BW_SNAP_ROWS, BCX_BW_VIA_ROWS)] {
                    if via & bit != 0 { self.bc_exact_stats[at] += 1; }
                }
            }
        }
        self.conv_widen[CONV_WIDEN_MERGES] += merges;
        self.conv_widen[CONV_WIDEN_PROMOS] += promos;
        self.conv_widen[CONV_WIDEN_GAP_REFUSED] += refused;
        self.bc_exact_stats[BCX_LEVEL_CAP_REFUSED] += level_cap_refused;
        if merges + promos + blocks != 0 {
            self.conv_widen[CONV_WIDEN_EXACT_BYTES] += before;
            self.conv_widen[CONV_WIDEN_WIDE_BYTES] += range_bytes(ranges);
        }
        (merges, promos)
    }

    /// `CONV_WIDEN_BLOCK` for one range: `[lo, hi)` grown so that each partial level piece needs no preserve. It grows to exact BC
    /// pieces (`exact`: only if cutting is on), to whole layout blocks of one row, or to whole block rows, whichever is smallest,
    /// and every added byte must be `Both`.
    /// Ok: the new range and the BW_SNAP_* taken. Err: the BCX_BW_* reason (a piece refused on `Both` before no shape, before only
    /// tail or linear pieces, before already whole).
    fn block_widen_range(st: &Stor, lo: u64, hi: u64) -> Result<(u64, u64, u32), usize> {
        let Some(all) = st.tex_all.as_ref() else { return Err(BCX_BW_NOT_OK) };
        let (mut nlo, mut nhi, mut via) = (lo, hi, 0u32);
        let (mut saw_tail, mut saw_shape, mut saw_both) = (false, false, false);
        for n in 0..(all.planes as usize).min(2) {
            let p = &all.plane[n];
            if p.slab == 0 || hi <= p.at || lo >= p.at.saturating_add(p.bytes) { continue; }
            if p.eq == TEX_LINEAR { saw_tail = true; continue; }
            let first = if lo > p.at { (lo - p.at) / p.slab } else { 0 };
            let mut sl = first;
            while sl < p.slabs as u64 && p.at.saturating_add(sl.saturating_mul(p.slab)) < hi {
                let slab_at = p.at + sl * p.slab;
                for k in 0..(p.levels as usize).min(15) {
                    let v = &p.level[k];
                    let (from, to) = (slab_at + v.base, slab_at + v.base + v.bytes);
                    let (l, h) = (lo.max(from), hi.min(to));
                    if l >= h || (l == from && h == to) { continue; }
                    if k >= p.tail as usize { saw_tail = true; continue; }
                    if v.pitch == 0 || p.log2 > 20 { saw_shape = true; continue; }
                    let blk = 1u64 << p.log2;
                    let pitch = u64::from(v.pitch);
                    let whole_at = |a: u64, b: u64| {
                        let (b0, b1) = ((a - from) >> p.log2, (b - 1 - from) >> p.log2);
                        (a - from) % blk == 0 && (b - from) % blk == 0
                            && (b0 / pitch == b1 / pitch || (b0 % pitch == 0 && b1 % pitch == pitch - 1))
                    };
                    if whole_at(l, h) || all.bc_exact_pieces(n, k, from, l, h).is_some() { continue; }
                    let snap = |g: u64| (from + ((l - from) / g) * g, (from + (h - from).div_ceil(g) * g).min(to));
                    let mut pick = None;
                    if let Some(m) = all.bc_exact_map(n, k) {
                        let (a, b) = snap(1u64 << m.min_log2);
                        if all.bc_exact_pieces(n, k, from, a, b).is_some() { pick = Some((a, b, BW_SNAP_EXACT)); }
                    }
                    if pick.is_none() {
                        let (a, b) = snap(blk);
                        if b > a && whole_at(a, b) { pick = Some((a, b, BW_SNAP_BLOCK)); }
                    }
                    if pick.is_none() {   // a range across block rows: the whole rows it touches
                        let (a, b) = snap(pitch << p.log2);
                        if b > a && whole_at(a, b) { pick = Some((a, b, BW_SNAP_ROWS)); }
                    }
                    let Some((a, b, kind)) = pick else { saw_shape = true; continue };
                    if !(Self::bytes_all_both(st, a, l) && Self::bytes_all_both(st, h, b)) { saw_both = true; continue; }
                    nlo = nlo.min(a);
                    nhi = nhi.max(b);
                    via |= kind;
                }
                sl += 1;
            }
        }
        if (nlo, nhi) != (lo, hi) { return Ok((nlo, nhi, via)); }
        Err(if saw_both { BCX_BW_NOT_BOTH } else if saw_shape { BCX_BW_NO_SHAPE } else if saw_tail { BCX_BW_TAIL }
            else { BCX_BW_ALREADY_WHOLE })
    }

    /// `emit_jobs_batch` of uploads after `widen_upload_ranges` (flags 0: exactly `emit_jobs_batch`).
    pub fn emit_jobs_batch_widen(&mut self, ranges: &[(StorId, u64, u64)], flags: u32) -> Vec<CohConvertJob> {
        if flags == 0 { return self.emit_jobs_batch(ranges, false); }
        let mut v = ranges.to_vec();
        v.sort_unstable_by_key(|&(s, lo, hi)| (s.0, lo, hi));
        let blocks0 = self.bc_exact_stats[BCX_BLOCK_WIDENED];
        let (m, p) = self.widen_upload_ranges(&mut v, flags);
        let ps0 = self.bc_exact_stats[BCX_PARTIAL_STILL];
        let jobs = self.emit_jobs_batch(&v, false);
        if flags & CONV_WIDEN_BLOCK != 0 {
            self.bc_exact_stats[BCX_PARTIAL_VIA_BLOCK_WIDEN] += self.bc_exact_stats[BCX_PARTIAL_STILL] - ps0;
        }
        if m + p != 0 || self.bc_exact_stats[BCX_BLOCK_WIDENED] != blocks0 {
            self.conv_widen[CONV_WIDEN_BATCH_JOBS] += jobs.len() as u64;
        }
        jobs
    }

    pub fn conv_widen_stats(&self) -> [u64; CONV_WIDEN_NSTATS] { self.conv_widen }

    fn bc_exact_add(&mut self, v: &[u64; BCX_NSTATS]) {
        for (a, b) in self.bc_exact_stats.iter_mut().zip(v.iter()) { *a += *b; }
    }
    pub fn bc_exact_stats(&self) -> [u64; BCX_NSTATS] { self.bc_exact_stats }

    pub fn emit_jobs_batch(&mut self, ranges: &[(StorId, u64, u64)], to_title: bool) -> Vec<CohConvertJob> {
        let mut out = Vec::new();
        let exact = !to_title;
        let mut bcx = [0u64; BCX_NSTATS];
        for &(sid, lo, hi) in ranges {
            if let Some(st) = self.stor(sid).filter(|s| s.handle != 0) {
                if let Some(ref all) = st.tex_all {
                    all.emit_jobs_ex(st.layout.va, st.handle, st.stencil, lo, hi, to_title, exact.then_some(&mut bcx),
                                     true, &mut out);
                }
            }
        }
        if exact { self.bc_exact_add(&bcx); }
        if !out.is_empty() {
            self.record_jobs(to_title, out.len() as u64, out.iter().map(|j| j.bytes).sum());
        }
        out
    }

    /// One range per changed run. See `diff_merge_jobs_ex`.
    pub fn diff_merge_jobs(
        &mut self, sid: StorId, si: u32, part: usize, page_part_bytes: &[u8; 16384], drop_merge_after: bool,
    ) -> Vec<CohConvertJob> {
        self.diff_merge_jobs_ex(sid, si, part, page_part_bytes, drop_merge_after, false)
    }

    /// `no_unmarked_writer`: the caller knows that no unmarked GPU write of the storage is in flight (it is tracked and
    /// has no live UAV row and no releasing row). Then a `merge_coalesce_ok` merge is diffed with `MERGE_COALESCE_GAP`
    /// and `MERGE_COALESCE_MAX_RUNS`; every other merge stays exact.
    pub fn diff_merge_jobs_ex(
        &mut self, sid: StorId, si: u32, part: usize, page_part_bytes: &[u8; 16384], drop_merge_after: bool,
        no_unmarked_writer: bool,
    ) -> Vec<CohConvertJob> {
        let ranges = if no_unmarked_writer && self.merge_coalesce_ok(sid, si, part) {
            self.diff_merge_coalesced(
                sid, si, part, page_part_bytes, drop_merge_after,
                super::coh_snap::MERGE_COALESCE_GAP, super::coh_snap::MERGE_COALESCE_MAX_RUNS,
            )
        } else {
            self.diff_merge(sid, si, part, page_part_bytes, drop_merge_after)
        };
        let raw = self.raw_ranges(sid, si, part, false);
        let owed = self.owed_take(sid, si, part);
        if ranges.is_empty() && raw.is_empty() && owed.is_empty() { return Vec::new(); }
        let batch: Vec<(StorId, u64, u64)> = ranges.into_iter().chain(owed).chain(raw.iter().filter(|r| r.2.is_empty()).map(|r| (r.0, r.1)))
            .map(|(lo, hi)| (sid, lo, hi)).collect();
        let ps0 = self.bc_exact_stats[BCX_PARTIAL_STILL];
        let mut jobs = if batch.is_empty() { Vec::new() } else { self.emit_jobs_batch(&batch, false) };
        for (lo, hi, not) in raw.into_iter().filter(|r| !r.2.is_empty()) {
            jobs.extend(self.emit_jobs_batch(&[(sid, lo, hi)], false).into_iter().filter(|j| !job_in(j, &not)));
        }
        self.bc_exact_stats[BCX_PARTIAL_VIA_MERGE] += self.bc_exact_stats[BCX_PARTIAL_STILL] - ps0;
        jobs
    }

    pub fn touch_readback_jobs(
        &mut self, part_bytes: Option<&[u8; 16384]>, items: &[(StorId, u32, usize, u64, u64, bool)], edit: bool,
    ) -> Vec<CohConvertJob> {
        let mut out = Vec::new();
        let (mut n_up, mut b_up, mut n_dn, mut b_dn) = (0u64, 0u64, 0u64, 0u64);
        let mut dn_spans: Vec<(StorId, u64, u64)> = Vec::with_capacity(items.len());
        let mut bcx = [0u64; BCX_NSTATS];
        for &(sid, si, it_part, lo, hi, has_merge) in items {
            if it_part < 4 { self.undrawn_look(UNDRAWN_ACTIVATED, sid, si as usize, it_part); }
            if has_merge && it_part < 4 {
                let mut ranges: Vec<(u64, u64, Vec<CohArea>)> = part_bytes.map_or(Vec::new(), |pb| self.diff_merge(sid, si, it_part, pb, true))
                    .into_iter().map(|(lo, hi)| (lo, hi, Vec::new())).collect();
                // Written by address over the claim: into the texture first, so that the export leaves them as they are.
                ranges.extend(self.raw_ranges(sid, si, it_part, edit));
                let _ = self.raw_give(sid, si, it_part);
                if let Some(st) = self.stor(sid).filter(|s| s.handle != 0) {
                    if let Some(ref all) = st.tex_all {
                        for (rlo, rhi, not) in ranges {
                            let b0 = out.len();
                            all.emit_jobs_ex(st.layout.va, st.handle, st.stencil, rlo, rhi, false,
                                             Some(&mut bcx), true, &mut out);
                            drop_in(&mut out, b0, &not);
                            n_up += (out.len() - b0) as u64;
                            b_up += out[b0..].iter().map(|j| j.bytes).sum::<u64>();
                        }
                    }
                }
            }
            if lo < hi {
                dn_spans.push((sid, lo, hi));
            }
        }
        // Join download spans that touch, so that the readback of a whole storage is one export and not many 16 KiB
        // jobs.
        if dn_spans.len() > 1 {
            dn_spans.sort_unstable_by_key(|&(sid, lo, hi)| (sid.0, lo, hi));
        }
        let mut cur: Option<(StorId, u64, u64)> = None;
        for (sid, lo, hi) in dn_spans {
            match cur {
                Some((csid, clo, chi)) if csid == sid && lo <= chi => {
                    cur = Some((csid, clo, chi.max(hi)));
                }
                prev => {
                    if let Some((psid, plo, phi)) = prev {
                        if let Some(st) = self.stor(psid).filter(|s| s.handle != 0) {
                            if let Some(ref all) = st.tex_all {
                                let b0 = out.len();
                                all.emit_jobs(st.layout.va, st.handle, st.stencil, plo, phi, true, &mut out);
                                n_dn += (out.len() - b0) as u64;
                                b_dn += out[b0..].iter().map(|j| j.bytes).sum::<u64>();
                            }
                        }
                    }
                    cur = Some((sid, lo, hi));
                }
            }
        }
        if let Some((psid, plo, phi)) = cur {
            if let Some(st) = self.stor(psid).filter(|s| s.handle != 0) {
                if let Some(ref all) = st.tex_all {
                    let b0 = out.len();
                    all.emit_jobs(st.layout.va, st.handle, st.stencil, plo, phi, true, &mut out);
                    n_dn += (out.len() - b0) as u64;
                    b_dn += out[b0..].iter().map(|j| j.bytes).sum::<u64>();
                }
            }
        }
        bcx[BCX_PARTIAL_VIA_MERGE] += bcx[BCX_PARTIAL_STILL];   // every upload here is a diff merge
        self.bc_exact_add(&bcx);
        if n_up > 0 { self.record_jobs(false, n_up, b_up); }
        if n_dn > 0 { self.record_jobs(true, n_dn, b_dn); }
        out
    }

    /// A command writes `[lo_off, hi_off)` of `page` by address: the uploads of these bytes into every texture there that can be
    /// drawn, for directly behind the command on its own queue. A draw behind it then keeps them, and its claim on the whole part
    /// is right; the sync cannot do it, because it does not wait for the command.
    /// `held`: the command waits for a fence. Then parts that are not up to date count too: the next sync may take the bytes of
    /// before. `loose`: the range is wider than what is written, so parts whose newest bytes the texture has are left out.
    /// `drawn`: drawn in the same submit, which is reported later, so their parts can still count as `Stale`.
    pub fn raw_upload_page(&self, page: u32, lo_off: u64, hi_off: u64, held: bool, loose: bool, drawn: &[CohWrote], out: &mut Vec<CohConvertJob>) {
        if lo_off >= hi_off || page == MEM_NONE { return; }
        let Some(holders) = self.by_page.get(&page) else { return };
        for &(sid, si) in holders {
            let Some(st) = self.stor(sid).filter(|s| s.writable && !s.removed && s.handle != 0 && !s.sl_detach_pending
                && s.rep != Representation::SharedLinear) else { continue };
            let Some(all) = st.tex_all.as_ref() else { continue };
            let (sl, va, step) = (&st.slots[si as usize], st.layout.va, (st.layout.diff_step() as u64).max(1));
            let base = sl.va.wrapping_sub(va) as i64;   // a storage may begin inside the page
            let fresh = drawn.iter().any(|w| st.tex_ids.contains(&w.tex));
            let mut cur: Option<(u64, u64)> = None;
            for p in 0..4usize {
                let take = match sl.state[p] { PartState::Both => true, PartState::Gpu => !loose, PartState::Cpu => held, PartState::Stale => fresh, _ => false };
                if !take { continue; }
                let (slo, shi) = (sl.span_lo[p] as i64, sl.span_hi[p] as i64);
                let (lo, hi) = ((base + lo_off as i64).max(slo), (base + hi_off as i64).min(shi));
                if lo >= hi { continue; }
                // As in raw_wrote_page: an element is converted whole.
                let (lo, hi) = ((lo as u64 / step * step).max(slo as u64), (hi as u64).div_ceil(step).saturating_mul(step).min(shi as u64));
                cur = match cur {
                    Some((a, b)) if lo <= b => Some((a, b.max(hi))),
                    prev => {
                        if let Some((a, b)) = prev { all.emit_jobs_ex(va, st.handle, st.stencil, a, b, false, None, true, out); }
                        Some((lo, hi))
                    }
                };
            }
            if let Some((a, b)) = cur { all.emit_jobs_ex(va, st.handle, st.stencil, a, b, false, None, true, out); }
        }
    }

    pub fn export_gpu_raw_page_peek(&self, page: u32, lo_off: u64, hi_off: u64, out: &mut Vec<CohConvertJob>) {
        if lo_off >= hi_off || page == MEM_NONE { return; }
        let Some(holders) = self.by_page.get(&page) else { return };
        for &(sid, si) in holders {
            let Some(st) = self.stor(sid).filter(|s| !s.removed && s.n_gpu > 0 && s.handle != 0) else { continue };
            // The bytes of a SharedLinear texture are in guest memory already.
            if st.rep == Representation::SharedLinear || st.sl_detach_pending { continue; }
            let Some(all) = st.tex_all.as_ref() else { continue };
            let sl = &st.slots[si as usize];
            for part in 0..4usize {   // as in touch_readback_jobs
                let p_lo = (part as u64) * PART_BYTES;
                if sl.rawm & (1u8 << part) == 0 || lo_off >= p_lo + PART_BYTES || hi_off <= p_lo
                    || !sl.overlaps_in_page(st.layout.va, part, lo_off, hi_off) { continue; }
                for (rlo, rhi, not) in self.raw_ranges(sid, si, part, false) {
                    let b0 = out.len();
                    all.emit_jobs_ex(st.layout.va, st.handle, st.stencil, rlo, rhi, false, None, true, out);
                    drop_in(out, b0, &not);
                }
            }
            let mut cur: Option<(u64, u64)> = None;
            for part in 0..4usize {
                let p_lo = (part as u64) * PART_BYTES;
                if sl.state[part] != PartState::Gpu || lo_off >= p_lo + PART_BYTES || hi_off <= p_lo { continue; }
                if sl.part_va(part) < st.layout.va.saturating_add(st.layout.bytes)
                    && sl.overlaps_in_page(st.layout.va, part, lo_off, hi_off)
                    && sl.span_lo[part] < sl.span_hi[part]
                {
                    let (lo, hi) = (sl.span_lo[part], sl.span_hi[part]);
                    match cur {
                        Some((clo, chi)) if lo <= chi => cur = Some((clo, chi.max(hi))),
                        prev => {
                            if let Some((plo, phi)) = prev {
                                all.emit_jobs(st.layout.va, st.handle, st.stencil, plo, phi, true, out);
                            }
                            cur = Some((lo, hi));
                        }
                    }
                }
            }
            if let Some((plo, phi)) = cur {
                all.emit_jobs(st.layout.va, st.handle, st.stencil, plo, phi, true, out);
            }
        }
    }

    /// A storage, a removed one included, that has bytes of `[lo_off, hi_off)` on `page` newer than guest memory; 0 for none. What a
    /// read-only texture over these bytes would be `Stale` for. Asks only.
    pub fn gpu_newer_in_page(&self, page: u32, lo_off: u64, hi_off: u64) -> u32 {
        if page == MEM_NONE { return 0; }
        let Some(holders) = self.by_page.get(&page) else { return 0 };
        holders.iter().find(|&&(sid, si)| self.stor(sid).is_some_and(|st| {
            let sl = &st.slots[si as usize];
            (0..4usize).any(|p| sl.state[p] == PartState::Gpu && sl.overlaps_in_page(st.layout.va, p, lo_off, hi_off))
        })).map_or(0, |&(sid, _)| sid.0)
    }

    /// Lists the `PartState::Gpu` parts of PrivateTwins on `page` that overlap `[lo_off, hi_off)`, with each storage's
    /// `write_gen`, when a raw export is queued. They are committed by `commit_gpu_raw_items` when the GPU has done it,
    /// never before.
    pub fn snapshot_gpu_raw_page(&self, page: u32, lo_off: u64, hi_off: u64, out: &mut Vec<CohRawCommitItem>) {
        if lo_off >= hi_off || page == MEM_NONE { return; }
        let Some(holders) = self.by_page.get(&page) else { return };
        for &(sid, si) in holders {
            let Some(st) = self.stor(sid).filter(|s| {
                !s.removed && s.n_gpu > 0 && s.handle != 0
                    && s.rep == Representation::PrivateTwin && !s.sl_detach_pending && s.tex_all.is_some()
            }) else { continue };
            let sl = &st.slots[si as usize];
            for part in 0..4usize {
                let p_lo = (part as u64) * PART_BYTES;
                if sl.state[part] != PartState::Gpu || lo_off >= p_lo + PART_BYTES || hi_off <= p_lo { continue; }
                let bit = 1u8 << part;
                if ((sl.busy | sl.marking | sl.gmerge | sl.rawm) & bit) != 0 { continue; }
                if sl.part_va(part) < st.layout.va.saturating_add(st.layout.bytes)
                    && sl.overlaps_in_page(st.layout.va, part, lo_off, hi_off)
                    && sl.span_lo[part] < sl.span_hi[part]
                {
                    out.push(CohRawCommitItem {
                        stor_id: sid.0,
                        slot_idx: si,
                        page,
                        part: part as u8,
                        _pad: [0; 3],
                        write_gen: st.write_gen,
                    });
                }
            }
        }
    }

    // A view pins even a released storage until its export ends. What a command wrote by address since, or a mark on its way,
    // doesn't keep the claim alive: the surface's bytes are home, and that write is newer in memory.
    pub(super) fn raw_item_matches(&self, it: &CohRawCommitItem, pinned: bool) -> bool {
        let part = it.part as usize;
        if part >= 4 || it.page == MEM_NONE { return false; }
        self.stor(StorId(it.stor_id)).is_some_and(|st| {
            (pinned || !st.removed)
                && st.n_gpu > 0
                && st.handle != 0
                && st.rep == Representation::PrivateTwin
                && !st.sl_detach_pending
                && st.tex_all.is_some()
                && st.write_gen == it.write_gen
                && st.slots.get(it.slot_idx as usize).is_some_and(|sl| {
                    sl.page == Some(it.page)
                        && sl.state[part] == PartState::Gpu
                        && (sl.busy | sl.gmerge | if pinned { 0 } else { sl.marking | sl.rawm }) & (1 << part) == 0
                        && sl.span_lo[part] < sl.span_hi[part]
                })
        })
    }

    /// Commits listed parts `Gpu -> Both` with `MEM_R` marks, after the export ticket has ended. A part is skipped if its
    /// storage was removed, flipped, remapped or written meanwhile (`write_gen`), or if it is not plain `Gpu` any more
    /// (`busy`, `marking`, `gmerge`). Returns the parts changed.
    pub fn commit_gpu_raw_items(&mut self, items: &[CohRawCommitItem], marks: &mut Vec<CohMark>) -> u32 {
        if items.is_empty() { return 0; }
        let mut n = 0u32;
        for it in items {
            if !self.raw_item_matches(it, false) { continue; }
            let part = it.part as usize;
            let sid = StorId(it.stor_id);
            self.set_part_state_why(sid, it.slot_idx as usize, part, PartState::Both, 8);
            self.want_mark(Some(it.page), part, marks);
            n += 1;
        }
        n
    }

    /// Commits the exported `Gpu` parts on `page` that overlap `[lo_off, hi_off)` to `Both` with `MEM_R` marks, so that
    /// repeated raw reads don't export the same bytes every frame. Parts with `busy`, `marking` or `gmerge` are skipped.
    /// Returns the parts changed.
    pub fn commit_gpu_raw_page(&mut self, page: u32, lo_off: u64, hi_off: u64, marks: &mut Vec<CohMark>) -> u32 {
        let mut items = Vec::new();
        self.snapshot_gpu_raw_page(page, lo_off, hi_off, &mut items);
        self.commit_gpu_raw_items(&items, marks)
    }

    /// The texture -> guest jobs for `Gpu` parts on `page` that overlap `[lo_off, hi_off)`, contiguous parts joined,
    /// SharedLinear left out. Counts `jobs_to_title` and commits the parts `Gpu -> Both`.
    #[cfg(test)]
    pub fn export_gpu_raw_page(
        &mut self,
        page: u32,
        lo_off: u64,
        hi_off: u64,
        out: &mut Vec<CohConvertJob>,
        marks: &mut Vec<CohMark>,
    ) {
        let before = out.len();
        self.export_gpu_raw_page_peek(page, lo_off, hi_off, out);
        let n_emitted = (out.len() - before) as u64;
        if n_emitted > 0 {
            let b_emitted: u64 = out[before..].iter().map(|j| j.bytes).sum();
            self.record_jobs(true, n_emitted, b_emitted);
        }
        let _ = self.commit_gpu_raw_page(page, lo_off, hi_off, marks);
    }
}
