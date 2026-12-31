// xn_rt.h: MC2-RT-GPU read-through of deferred twins (xn/mcore2/10_RT_GPU.md, contract 09_READTHROUGH.md).
//
// With XNATIVE_READTHROUGH=1 every raw guest READ of a translated shader checks a GPU bitmap of 4 KiB guest pages
// (src/gpuc/compile/readthrough.c). On a hit, a non-inlined slow path finds the deferred twin whose byte range holds the
// address (a sorted table of entries), decodes the address to (level, x, y, z, byte) with the inverse of the twin's
// swizzle equation, reads the texel(s) through the entry's resource ID and assembles the guest-layout bytes: exactly what
// the twin's export would store (the export is a bit copy plus the bits-only scatter of tex_layout.c).
//
// The entry struct and the decode below are written ONCE, in the common subset of C and the Metal shading language
// (types uint/ulong, explicit casts, no C++), inside the macro XN_RT_SRC: C translation units that define
// XN_RT_INSTANTIATE compile it (tests), and gpuc embeds the same tokens as MSL text (readthrough.c), so the CPU tests run
// the exact decode the GPU runs. Inside XN_RT_SRC only block comments are allowed.
//
// GPU buffer layout (32-bit words unless noted; one buffer, shared storage, resident; env word 14 (byte 112) = its GPU address | the root):
//   [0, 64)                       header: XN_RT_H_* (GPU counters in words 2..31; the counting form's bins 32..47; CPU-written MODE at word 48)
//   [64, 64 + XN_RT_SUM_WORDS)    summary: bit s set iff L1 word s is non-zero (one bit per 32 pages = 128 KiB)
//   then XN_RT_L1_WORDS           L1: one bit per aperture page p = (VA - 0x80_0000_0000) >> 12
//   at XN_RT_SAMPLE_OFF (bytes)   mismatch samples: XN_RT_SAMPLES of XnRtSample
//   at XN_RT_ENT_OFF (bytes)      entries: a pool of XN_RT_SLOTS XnRtTwin (MC2-RTTAB; was a ring of sorted slices)
//   at XN_RT_NODE_OFF, _LEAF_OFF, _SUB_OFF   the radix tree's pools (see XN_RT_NODES below)
#ifndef XN_RT_H
#define XN_RT_H

#ifndef __METAL_VERSION__
#include <stddef.h>
#include <stdint.h>
typedef unsigned int uint;    // the MSL names, so XN_RT_SRC compiles as C (identical redeclarations are allowed)
typedef unsigned long ulong;  // 64-bit on arm64 macOS
typedef unsigned short ushort;
#endif

#define XN_RT_BASE_VA 0x8000000000ull
#define XN_RT_PAGES 133169152u           // aperture [0x80_0000_0000, 0xFF_0000_0000) / 4 KiB (g_in_aperture)
#define XN_RT_L1_WORDS 4161536u          // XN_RT_PAGES / 32
#define XN_RT_SUM_WORDS 130048u          // XN_RT_L1_WORDS / 32
#define XN_RT_HDR_WORDS 64u
#define XN_RT_SUM_AT 64u                 // word offsets
#define XN_RT_L1_AT (64u + 130048u)
#define XN_RT_SAMPLES 256u
#define XN_RT_SAMPLE_OFF_N 17170432      // bytes: align_up((64 + 130048 + 4161536) * 4, 4096)
#define XN_RT_ENT_OFF_N 17186816         // bytes: XN_RT_SAMPLE_OFF + 256 * 64
#define XN_RT_SAMPLE_OFF ((unsigned long long)XN_RT_SAMPLE_OFF_N)
#define XN_RT_ENT_OFF ((unsigned long long)XN_RT_ENT_OFF_N)
#define XN_RT_ENTRY_BYTES 704u
// MC2-RTTAB (Structure 1, D-LEAD-RTTAB-R2, consult_rttab/neon_xhigh.md): the entries are a fixed pool of XN_RT_SLOTS
// immutable XnRtTwin at XN_RT_ENT_OFF (slot 0: the empty entry, va = end = 0), indexed by a persistent
// (path-copying) radix tree over the aperture's 4 KiB pages, 512 x 512 x 512, whose root a ticket latches at encode:
//   nodes  (XN_RT_NODES x 512 uint): L0 roots (index pg >> 18) and L1 nodes (index (pg >> 9) & 511). An L0 word is an
//          L1 node; an L1 word is a leaf, or bit 31 | slot: one twin covers the whole 2 MiB.
//   leaves (XN_RT_LEAVES x 512 ushort, index pg & 511): a slot (bits 0..13; the only twin on the page), or bit 15 | sub:
//          two or more twins share the page.
//   subs   (XN_RT_SUBS x 16 ushort, index (va >> 8) & 15): the slot of each 256 B block of a shared page.
// Index 0 of each pool is all 0 and never allocated, so the lookup (xn_rt_slot) is loop- and branch-free: an empty
// word leads to index 0 and slot 0. A version is never written once published; an apply copies the path it changes.
#ifndef XN_RT_NODES  // overridable only for CPU sizing experiments (rt_actreplay_x)
#define XN_RT_NODES 4096u
#endif
#ifndef XN_RT_LEAVES
#define XN_RT_LEAVES 16384u
#endif
#ifndef XN_RT_SUBS
#define XN_RT_SUBS 4096u
#endif
#define XN_RT_SLOTS 16384u
// The root a ticket reads is latched at encode into the env word the shaders take the buffer address from (env + 104,
// readthrough.c g_rx_base): the buffer is 4 KiB aligned, so its low 12 bits carry the root (XN_RT_NODES <= 4096).
// Byte offsets as numbers for the MSL text (the default pool sizes; rt_actreplay_x overrides them with XN_RT_SIZING).
#define XN_RT_NODE_OFF_N 28721152        // XN_RT_ENT_OFF + 16384 * 704
#define XN_RT_LEAF_OFF_N 37109760        // + 4096 * 2048
#define XN_RT_SUB_OFF_N 53886976         // + 16384 * 1024
#define XN_RT_NODE_OFF (XN_RT_ENT_OFF + (unsigned long long)XN_RT_SLOTS * XN_RT_ENTRY_BYTES)
#define XN_RT_LEAF_OFF (XN_RT_NODE_OFF + (unsigned long long)XN_RT_NODES * 2048ull)
#define XN_RT_SUB_OFF (XN_RT_LEAF_OFF + (unsigned long long)XN_RT_LEAVES * 1024ull)
#define XN_RT_BUF_BYTES (XN_RT_SUB_OFF + (unsigned long long)XN_RT_SUBS * 32ull)
#define XN_RT_HUGE 0x80000000u
#define XN_RT_SHARED 0x8000u
#define XN_RT_SLOT_MASK 0x3fffu

// Header words. MODE: 0 SHADOW (test mode: the slow path runs in full, compares and counts, and returns the MEMORY bytes),
// 1 LIVE (returns the twin bytes; only the live core enables it, xnRtSetMode). Counters are simd-reduced atomics.
// MC2-RTTAB (iv): the CPU-written MODE sits on the header's second 128 B line (words 32..63), off the check forms' GPU
// atomics (words 0..31). Words 16..47 are the counting form's (XNATIVE_READTHROUGH=count, a measurement mode that never
// reads MODE): MODE is word 48, past them. Word 0 (the old slice version) is unused: the root comes with the env.
enum {
  XN_RT_H_MODE = 48,
  XN_RT_H_SLOW = 2,      // slow-path accesses (lanes)
  XN_RT_H_TWIN = 3,      // accesses that found a twin and read at least one texel
  XN_RT_H_NOTWIN = 4,    // accesses on a set page but outside every entry (guest memory)
  XN_RT_H_MISMATCH = 5,  // accesses whose twin bytes differ from the memory bytes the site loaded
  XN_RT_H_RETRY = 6,     // multi-texel accesses that saw a change between two reads and read again
  XN_RT_H_TORN = 7,      // multi-texel accesses still changing after XN_RT_ROUNDS reads (last read kept)
  XN_RT_H_BVH = 8,       // BVH/HW-RT reads whose bytes lie inside an entry (A-BVH-NOT-TWIN violated: fail loud)
  XN_RT_H_NSAMPLE = 9,   // mismatch samples taken (the first XN_RT_SAMPLES are stored)
  XN_RT_H_BYTES = 10,    // bytes compared (accesses that found a twin)
  XN_RT_H_PCLUSTER = 11, // POISON-COMPARE: cold cluster entries (a lane whose cluster had a poison-rule hit)
  XN_RT_H_PSLOT = 12,    //   ... slots of those clusters whose own rule hit (each runs the full check)
  XN_RT_H_PFMT8 = 13,    //   (retired: 8-bit elements now compare their byte; stays 0)
};
// POISON-COMPARE (XNATIVE_READTHROUGH=poison, neon Layer A): while a twin is deferred its guest bytes hold this sentinel
// (a quiet NaN in both f16 halves and as f32). A raw read compares the bits it loaded; only a hit runs the full check.
#define XN_RT_POISON 0x7fd37fd3u
#define XN_RT_ROUNDS 4u

#define XN_RT_TYPES \
typedef struct XnRtTwin { \
  ulong va, end, tex, at, slab; \
  ulong lbase[15]; \
  uint kind, fmt, e, linear, log2, bw, bh, bd, levels, id, pad0, pad1; \
  uint lbytes[15], pitch[15], w[15], h[15], d[15]; \
  uint ax[12], ay[12], az[8], inv[16]; \
  uint pad2; \
} XnRtTwin; \
typedef struct XnRtSample { ulong va; uint id, nbytes, twin[4], mem[4], round, pad[3]; } XnRtSample;
#define XN_RT_FUNCS \
/* Offset o (bytes from the twin's VA) -> c[0..4] = x, y, z (slice or depth), level, byte in the element. 0: not a byte \
   of a texel of plane 0 (metadata, padding, a gap, past the end): the export never writes it. */ \
static inline uint xn_rt_decode(XN_RT_DEV XnRtTwin *t, ulong o, XN_RT_THR uint *c) { \
  if (o < t->at || o >= t->end - t->va) return 0u; \
  o -= t->at; \
  ulong sl = o / t->slab; \
  ulong r = o - sl * t->slab; \
  uint k = 0u, found = 0u; \
  for (uint i = 0u; i < t->levels; i++) \
    if (r >= t->lbase[i] && r < t->lbase[i] + (ulong)t->lbytes[i]) { k = i; found = 1u; } \
  if (found == 0u) return 0u; \
  ulong rr = r - t->lbase[k]; \
  ulong blk = rr >> t->log2; \
  uint in = (uint)(rr & ((1ul << t->log2) - 1ul)); \
  uint by = (uint)(blk / (ulong)t->pitch[k]); \
  uint bx = (uint)(blk - (ulong)by * (ulong)t->pitch[k]); \
  uint xh = bx << t->bw, yh = by << t->bh, zh = (uint)sl << t->bd; \
  uint xl = 0u, yl = 0u, zl = 0u; \
  if (t->linear != 0u) { \
    xl = in >> t->e; \
  } else { \
    uint f = 0u; \
    for (uint i = 0u; i < 12u; i++) { \
      if (((xh >> i) & 1u) != 0u) f ^= t->ax[i]; \
      if (((yh >> i) & 1u) != 0u) f ^= t->ay[i]; \
    } \
    for (uint i = 0u; i < 8u; i++) if (((zh >> i) & 1u) != 0u) f ^= t->az[i]; \
    uint in2 = in ^ f, v = 0u; \
    for (uint j = t->e; j < t->log2; j++) if (((in2 >> j) & 1u) != 0u) v ^= t->inv[j]; \
    xl = v & 0xfffu; yl = (v >> 12) & 0xfffu; zl = v >> 24; \
  } \
  uint x = xh | xl, y = yh | yl, z = zh | zl; \
  if (x >= t->w[k] || y >= t->h[k] || z >= t->d[k]) return 0u; \
  c[0] = x; c[1] = y; c[2] = z; c[3] = k; c[4] = in & ((1u << t->e) - 1u); \
  return 1u; \
} \
/* One pass: the twin bytes of the access [o, o + n) (o from the twin's VA, n <= 16) into w (words of the 4-aligned span \
   starting at o & ~3; other bytes untouched). Each element is read once (XN_RT_TEXEL fills its little-endian bits). \
   Returns the number of texels read. */ \
static inline uint xn_rt_fill(XN_RT_DEV XnRtTwin *t, ulong o, uint n, XN_RT_THR uint *w) { \
  uint texels = 0u, bits[4] = {0u, 0u, 0u, 0u}, c[5] = {0u, 0u, 0u, 0u, 0u}, have = 0u; \
  ulong base = o & ~3ul, cur = ~0ul; \
  uint es = 1u << t->e; \
  for (uint i = 0u; i < n; i++) { \
    ulong p = o + (ulong)i; \
    ulong el = p & ~((ulong)es - 1ul); \
    if (el != cur) { \
      cur = el; \
      have = xn_rt_decode(t, el, c); \
      if (have != 0u) { XN_RT_TEXEL(t, c, bits); texels++; } \
    } \
    if (have != 0u) { \
      uint b = (uint)(p - el); \
      uint v = (bits[b >> 2] >> (8u * (b & 3u))) & 0xffu; \
      uint q = (uint)(p - base); \
      w[q >> 2] = (w[q >> 2] & ~(0xffu << (8u * (q & 3u)))) | (v << (8u * (q & 3u))); \
    } \
  } \
  return texels; \
} \
/* The twin bytes of one access, single-copy atomic against twin writes (09 Serialisation): an access served by one \
   texel is one read; an access over several texels is read again until two reads agree (at most XN_RT_ROUNDS reads). \
   m: the memory words the site loaded (bytes outside every texel stay); out: the result. Returns the reads made; \
   XN_RT_ROUNDS + 1 if the last two still differed (torn: the last read is kept, counted). */ \
static inline uint xn_rt_gather(XN_RT_DEV XnRtTwin *t, ulong o, uint n, XN_RT_THR const uint *m, XN_RT_THR uint *out) { \
  uint a[5] = {m[0], m[1], m[2], m[3], m[4]}; \
  uint texels = xn_rt_fill(t, o, n, a); \
  uint rounds = 1u; \
  if (texels > 1u) { \
    uint same = 0u; \
    while (same == 0u && rounds < XN_RT_ROUNDS) { \
      uint b[5] = {m[0], m[1], m[2], m[3], m[4]}; \
      (void)xn_rt_fill(t, o, n, b); \
      rounds++; \
      same = (a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3] && a[4] == b[4]) ? 1u : 0u; \
      for (uint k = 0u; k < 5u; k++) a[k] = b[k]; \
    } \
    if (same == 0u) rounds = XN_RT_ROUNDS + 1u; \
  } \
  for (uint k = 0u; k < 5u; k++) out[k] = a[k]; \
  return texels == 0u ? 0u : rounds; \
} \
/* (v-c) descriptor-level check: 1 iff no 4 KiB page of [e0, e0 + n) (aperture VA, n >= 1) has its bit. R: the buffer's \
   words. The summary bit of an L1 word is set whenever the word is non-zero (xnRtApply), so a clear summary bit proves \
   the word's 32 pages clear. The caller bounds n (the loop visits one L1 word per 128 KiB). */ \
static inline uint xn_rt_range_clean(XN_RT_DEV uint *R, ulong e0, ulong n) { \
  uint p0 = (uint)((e0 - 0x8000000000ul) >> 12), p1 = (uint)((e0 + n - 1ul - 0x8000000000ul) >> 12); \
  for (uint wd = p0 >> 5; wd <= (p1 >> 5); wd++) { \
    if (((R[64u + (wd >> 5)] >> (wd & 31u)) & 1u) == 0u) continue; \
    uint lo = wd == (p0 >> 5) ? (p0 & 31u) : 0u, hi = wd == (p1 >> 5) ? (p1 & 31u) : 31u; \
    uint mask = (hi == 31u ? 0xffffffffu : ((1u << (hi + 1u)) - 1u)) & ~((1u << lo) - 1u); \
    if ((R[64u + 130048u + wd] & mask) != 0u) return 0u; \
  } \
  return 1u; \
} \
/* POISON-COMPARE: 1 iff a read must run the full check. kind 0: n (1..4) dwords loaded 4-aligned, r0..r3 as loaded (words \
   the site did not load are 0); contig: the n words are contiguous and all loaded (a global load) -> its first and last \
   word; else (a buffer load: strided, or cut by the descriptor's range) every word. kind 1: a 2-aligned 16-bit load r0 -> \
   its half. Sound when every deferred footprint is >= 16 B with 4-aligned ends (the executor poisons 256 B-aligned \
   subresources): a contiguous load of <= 16 B overlapping one overlaps its first or last word. 8-bit, formatted and \
   unaligned 16-bit reads keep the bitmap check. An 8-bit load (kind 3; r1 = its address's low bit) compares its byte \
   exactly: the sentinel's bytes are 0xd3 at even and 0x7f at odd addresses (little-endian 0x7fd37fd3, 4-aligned \
   footprints). */ \
static inline uint xn_rt_pslot(uint kind, uint n, uint contig, uint r0, uint r1, uint r2, uint r3) { \
  if (kind == 1u) return (r0 & 0xffffu) == (XN_RT_POISON & 0xffffu) ? 1u : 0u; \
  if (kind == 3u) return (r0 & 0xffu) == ((r1 & 1u) != 0u ? (XN_RT_POISON >> 8 & 0xffu) : (XN_RT_POISON & 0xffu)) ? 1u : 0u; \
  uint last = n == 1u ? r0 : n == 2u ? r1 : n == 3u ? r2 : r3; \
  if (contig != 0u) return (r0 == XN_RT_POISON || last == XN_RT_POISON) ? 1u : 0u; \
  return (r0 == XN_RT_POISON || (n > 1u && r1 == XN_RT_POISON) || (n > 2u && r2 == XN_RT_POISON) || (n > 3u && r3 == XN_RT_POISON)) ? 1u : 0u; \
}
#define XN_RT_SRC XN_RT_TYPES XN_RT_FUNCS XN_RT_TREE_FUNCS
// MC2-RTTAB: the radix lookup (written once for C and MSL: readthrough.c embeds it after XN_RT_FUNCS). va must be inside
// the aperture. Returns the slot the tree holds for
// va's page (or 256 B block); the caller compares va with the slot's [va, end) (slot 0 never contains va).
#define XN_RT_TREE_FUNCS \
static inline uint xn_rt_slot(XN_RT_DEV uint *nodes, XN_RT_DEV ushort *leaves, XN_RT_DEV ushort *subs, uint root, ulong va) { \
  uint pg = (uint)((va - 0x8000000000ul) >> 12); \
  uint a = nodes[(root << 9) + (pg >> 18)]; \
  uint w = nodes[(a << 9) + ((pg >> 9) & 511u)]; \
  uint big = w >> 31; \
  uint l = (uint)leaves[((big != 0u ? 0u : w) << 9) + (pg & 511u)]; \
  uint s = big != 0u ? (w & 0x3fffu) : l; \
  uint q = (s & 0x8000u) != 0u ? (s & 0x7fffu) : 0u; \
  uint b = (uint)subs[(q << 4) + ((uint)(va >> 8) & 15u)]; \
  return q != 0u ? b : (s & 0x3fffu); \
} \
static inline int xn_rt_find3(XN_RT_DEV uint *nodes, XN_RT_DEV ushort *leaves, XN_RT_DEV ushort *subs, XN_RT_DEV XnRtTwin *pool, uint root, ulong va) { \
  uint s = xn_rt_slot(nodes, leaves, subs, root, va); \
  return (va >= pool[s].va && va < pool[s].end) ? (int)s : -1; \
} \
/* (iii) an access of n bytes at va: the slots of its first and last byte; they differ only when the access straddles \
   a 256 B boundary between two twins (adjacent blocks of one shared page, or of two pages). */ \
static inline void xn_rt_find_span(XN_RT_DEV uint *nodes, XN_RT_DEV ushort *leaves, XN_RT_DEV ushort *subs, XN_RT_DEV XnRtTwin *pool, uint root, ulong va, uint n, XN_RT_THR int *f) { \
  ulong l = va + (ulong)(n - 1u); \
  f[0] = xn_rt_find3(nodes, leaves, subs, pool, root, va); \
  f[1] = ((va ^ l) >> 8) != 0ul ? xn_rt_find3(nodes, leaves, subs, pool, root, l) : f[0]; \
}

#ifndef __METAL_VERSION__
#ifdef __cplusplus
extern "C" {
#endif
// The C instantiation (types and, with XN_RT_INSTANTIATE, the functions). XN_RT_TEXEL(t, c, bits) must be defined by
// the including test before XN_RT_INSTANTIATE code is used: it fills bits[0..3] with the element's little-endian bits.
#define XN_RT_DEV const
#define XN_RT_THR
XN_RT_TYPES
XN_RT_TREE_FUNCS
#ifdef XN_RT_INSTANTIATE
XN_RT_FUNCS
#endif
#undef XN_RT_DEV
#undef XN_RT_THR
_Static_assert(sizeof(XnRtTwin) == XN_RT_ENTRY_BYTES, "XnRtTwin layout (MSL static_assert matches)");
_Static_assert(sizeof(XnRtSample) == 64, "XnRtSample layout");
_Static_assert(XN_RT_SAMPLE_OFF >= (64ull + XN_RT_SUM_WORDS + XN_RT_L1_WORDS) * 4ull && XN_RT_SAMPLE_OFF % 4096u == 0 &&
               XN_RT_ENT_OFF == XN_RT_SAMPLE_OFF + 256ull * 64ull,
               "rt buffer layout");
_Static_assert(XN_RT_L1_WORDS * 32u == XN_RT_PAGES && XN_RT_SUM_WORDS * 32u == XN_RT_L1_WORDS, "rt bitmap");
_Static_assert(XN_RT_NODES <= 4096u, "the root rides in the low 12 bits of the 4 KiB-aligned buffer address");
#ifndef XN_RT_SIZING
_Static_assert(XN_RT_NODE_OFF == XN_RT_NODE_OFF_N && XN_RT_LEAF_OFF == XN_RT_LEAF_OFF_N && XN_RT_SUB_OFF == XN_RT_SUB_OFF_N, "MSL pool offsets");
#endif

// Entry kinds (how the slow path reads the texel) and value classes.
enum { XN_RT_K_2D = 0, XN_RT_K_2DA = 1, XN_RT_K_3D = 2, XN_RT_K_DEPTH = 3, XN_RT_K_DEPTHA = 4 };
enum { XN_RT_F_BITS = 0, XN_RT_F_D16 = 1, XN_RT_F_D32F = 2 };

// Plane-0 layout of a twin as the export lays it (tex_layout.c, exposed by texRtPlane in src/tex).
typedef struct {
  uint64_t at, slab, bytes;
  uint32_t eq, e, log2, bw, bh, bd, levels, tail, slabs, block, planes, d3;
  uint64_t lbase[15], lbytes[15];
  uint32_t pitch[15], w[15], h[15], d[15];
  uint32_t ax[12], ay[12], az[8];  // the equation row (0 beyond the bits the address uses); eq 255: linear
} XnRtPlane;

// Fill an entry's layout fields (not va/end/tex/kind/id) from a plane; computes the GF(2) inverse of the equation
// over address bits [e, log2). 0 and `why`: not eligible (singular equation, tail level, more than one sample...).
int xnRtBuildEntry(const XnRtPlane *p, uint32_t fmt_class, XnRtTwin *out, char why[96]);
// The value class of a title format for read-through (tex.h TexFormat): XN_RT_F_BITS when a uint view of the element
// exists (family 0), XN_RT_F_D16 / XN_RT_F_D32F for one-plane depth; -1 otherwise (not eligible).
int xnRtFormatClass(uint32_t metal, uint32_t metal_uint, uint32_t bytes, uint32_t planes, uint32_t compressed);

// XNATIVE_READTHROUGH=1 (the gpuc variant + the executor buffer) and XNATIVE_RT_TEST_TWINS=N (test mode: gfx publishes the
// N largest eligible live writable twins, SHADOW). Strong in src/app/xn_config.c (gfx_device.c has a weak 0 for binaries without it).
int xnReadthroughFlag(void);
int xnRtTestTwins(void);

// ---- CPU side of the buffer (src/exec/xn_rt.c; no Metal). The executor owns the memory; these keep the bitmap, the
// pool and the tree. All calls are serialised by the caller (one lock), except xnRtRoot (any thread).
// MC2-RTTAB GPU-ordered retire: an apply builds a new version by copying the tree path it changes and publishes its root
// (xnRtRoot; the executor latches it into each draw's / dispatch's env at encode). Every item the new version stopped
// using (a copied or emptied node / leaf / sub, a dropped or replaced twin's slot) retires: the caller stamps it
// (xnRtStamp) with C = the newest ticket that may have latched an older root, read after the publish: the open (still
// encoding) ticket if there is one, else the last committed. An item is reused only once `ended` (xnRtSetEnded) >= its
// stamp. The entries an apply dropped (gone[]) retire with the same stamp: the caller frees their views then.
#define XN_RT_UNSTAMPED UINT64_MAX
enum { XN_RT_P_NODE = 0, XN_RT_P_LEAF = 1, XN_RT_P_SUB = 2, XN_RT_P_SLOT = 3, XN_RT_P_KINDS = 4 };
typedef struct { uint32_t kind, idx; uint64_t ticket; } XnRtRetired;
typedef struct { uint32_t id; uint64_t tex, va, end; } XnRtGone;
typedef struct XnRtState {
  uint32_t *words;          // the mapped buffer (XN_RT_BUF_BYTES), zero-filled
  uint32_t root;            // the published root node (0: empty); xnRtRoot reads it
  uint64_t versions;        // successful applies; version v is the tree the v-th published
  // gpu_order 1: retired items wait for their stamp; 0 (the RT-GPU test rule, a --neg): free once the apply published.
  // neg_nodes: (test --neg) tree items (not slots) free once published: a node a latched root reaches is reused.
  int gpu_order, neg_nodes;
  uint64_t ended;           // the last ended ticket the caller reported
  // pools: free stacks (index 0 never), and per item the versions [born, dead) whose tree reaches it
  uint32_t *free[XN_RT_P_KINDS], nfree[XN_RT_P_KINDS], cap[XN_RT_P_KINDS], used_hi[XN_RT_P_KINDS];
  uint64_t *born[XN_RT_P_KINDS], *dead[XN_RT_P_KINDS];
  XnRtRetired *ret; uint32_t nret, capret;
  // id -> slot (open addressing; slot 0 = empty)
  uint32_t *hid, *hslot, hcap;
  uint32_t live; uint64_t live_bytes;
  uint64_t refused_full[XN_RT_P_KINDS];  // applies refused because a pool had no free item
  uint64_t overfree;         // pushes past a free stack's capacity (an item freed twice): must stay 0
  uint64_t copied, copied_last, copied_max;  // bytes written into the pools (path copies, new entries): all, last apply, max
  uint32_t ngone;            // entries the last apply dropped or replaced (their views retire)
  XnRtGone *gone;
  // test hook: an item leaves a free stack (kind, index, the versions [born, dead) it was reachable in before)
  void (*on_reuse)(void *ctx, uint32_t kind, uint32_t idx, uint64_t born, uint64_t dead);
  void *reuse_ctx;
  uint64_t *mark; uint32_t *rm, *ns;  // apply scratch (internal)
} XnRtState;
void xnRtStateInit(XnRtState *s, void *mem);  // gpu_order 0; set it before the first apply
void xnRtStateFree(XnRtState *s);             // the CPU arrays (not the buffer)
static inline uint32_t xnRtRoot(const XnRtState *s) { return __atomic_load_n(&s->root, __ATOMIC_ACQUIRE); }
// GPU-ordered retire (gpu_order 1): report the in-order ended ticket, and stamp what the last applies retired with C.
// Returns the items stamped.
void xnRtSetEnded(XnRtState *s, uint64_t ended);
uint32_t xnRtStamp(XnRtState *s, uint64_t committed);
// Items of a pool in use (allocated: reachable from the current version or retiring).
uint32_t xnRtInUse(const XnRtState *s, uint32_t kind);
// The live entries: the slot of id (0: none), a slot's entry, and the CPU lookup (the shared xn_rt_find3) of va in the
// version whose root is `root` (-1: none, or va outside the aperture).
uint32_t xnRtSlotOf(const XnRtState *s, uint32_t id);
const XnRtTwin *xnRtSlotEntry(const XnRtState *s, uint32_t slot);
int xnRtFind(const XnRtState *s, uint32_t root, uint64_t va);
// The entry flags word (XnRtTwin.pad0 keeps its name in the shared MSL text, so flag-on MSL bytes do not change).
#define XN_RT_FLAGS(t) ((t)->pad0)
#define XN_RT_FL_FLUSHED 1u
// MC2-WP9 flushed state (13 §2 WT): set bit XN_RT_FL_FLUSHED on the live entries of ids[0..n) (release stores);
// the entry keeps it in later versions, a new execRtSet of the id clears it (a fresh entry). Returns the entries marked.
uint32_t xnRtFlushed(XnRtState *s, const uint32_t *ids, uint32_t n);

// ---- MC2-WP9 poison fill footprint (15 width rules, 13 §2 SetReadThrough ordering) ----
// The footprint is the twin's own bytes: the guest ranges of its export jobs (texJobsRange(.., to_title = 1) over the
// twin). xnRtPoisonRanges merges them (sorted, touching ranges joined) and refuses (0 and why) unless every merged
// range is 256-byte aligned and sized: such a twin must not be deferred (D-NODEFER). Never rounds a range outward
// (stride padding and packed mip tails it does not own stay untouched).
typedef struct { uint64_t va, end; } XnRtRange;
uint32_t xnRtPoisonRanges(const uint64_t *va, const uint64_t *bytes, uint32_t n, XnRtRange *out, uint32_t max, char why[96]);
// One convert job per range: kernel XN_RT_CONV_POISON, texture = the twin's exec handle (checked live), to_title 1,
// va/bytes = the range. Any convert path runs it (MAINT for SetReadThrough, the writer's lane for Fill).
#define XN_RT_CONV_POISON 0x50u
#define XN_RT_FILL_ALIGN 256u
// Writes min(n, max) jobs (GpuConvertJob, gpu_abi.h; void * keeps this header free of it); returns n.
uint32_t xnRtPoisonJobs(const XnRtRange *r, uint32_t n, uint32_t handle, void *out_jobs, uint32_t max);

// ---- MC2-WP9 PX4 check (fail loud; the rule itself is the core's: l4_pump, rt_reconcile) ----
// A fill of twin T (SetReadThrough's MAINT fill or a Fill lane job) and a flush of T are never in flight together.
// Issue at the action's issue, done at the TICKET_END of the item carrying it. Returns violations found by this call.
enum { XN_RT_PX4_FILL = 0, XN_RT_PX4_FLUSH = 1 };
#define XN_RT_PX4_SLOTS 4096u
typedef struct { uint32_t id, fill, flush; } XnRtPx4Ent;
typedef struct {
  XnRtPx4Ent e[XN_RT_PX4_SLOTS];  // open addressing by id; an entry with both counts 0 is reused
  uint64_t violations, overflow;
  uint32_t first_id, first_kind;
} XnRtPx4;
uint32_t xnRtPx4Issue(XnRtPx4 *p, int kind, const uint32_t *ids, uint32_t n);
void xnRtPx4Done(XnRtPx4 *p, int kind, const uint32_t *ids, uint32_t n);
// Pages of [va, end) whose bit is set (the Unexclude guard: 09 R4 requires 0 before a page is lifted).
uint32_t xnRtPagesSet(const XnRtState *s, uint64_t va, uint64_t end);
// The executor API (09 SetReadThrough / ClearReadThrough). One call makes one new version: the live entries minus those
// whose id is in drop[] (all of them if drop_all), plus add[] (an added id replaces its older entry); disjoint, inside
// the aperture, no two sharing a 256 B block, ids unique (else 0 and why: nothing changes; a pool with no free item:
// refused_full[kind]). Order: the new entries and the path copies are written, the root published, then the pages of
// added entries are set, then the pages of dropped entries are cleared except pages an entry still covers.
// So after it returns, a dropped twin's pages have no bit unless another entry holds them, and the caller may
// Unexclude them (R4: the core lifts a page only after its ClearReadThrough completed; xnRtPagesSet is the guard).
int xnRtApply(XnRtState *s, const XnRtTwin *add, uint32_t nadd, const uint32_t *drop, uint32_t ndrop, int drop_all, char why[96]);
#ifdef __cplusplus
}
#endif
#endif
#endif
