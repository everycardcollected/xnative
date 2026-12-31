// MC2-RAWPAGES (xn/mcore2/07_RAWPAGES.md): the Metal helpers of the raw-page variant. Emitted only when
// gpuOptions.rawpages is set and the shader marks pages (C.usesRawMark) or runs a BVH path (C.usesBvh), so flag-off
// MSL is byte-identical to the translator without this file.
//
// A raw guest access marks the 4 KiB guest page(s) it touches (the core's PAGE) in its ticket's slot. The slot's GPU
// address is the 64-bit word at byte 96 of buffer 0 (the executor writes a 128-byte env when the variant is on; 0 = no
// slot, no marks). Slot layout (include/xn_rawpages.h): 16 header words (word 0: XN_RP_F_* flags), then the R set and
// the W set, each [count, coarse, table[RP_CAP], list[RP_LIST], coarse L0[RP_COARSE], coarse summary[254]]: an
// open-addressing hash of touched pages (key = aperture page + 1) with the table indices inserted, for the drain, and a
// 64 KiB bitset for pages the hash could not take. Page p = (VA - 0x80_0000_0000)
// >> 12 for VA in the aperture [0x80_0000_0000, 0xFF_0000_0000) (bands 512..1019, g_in_aperture): the only VAs a raw
// access reaches as guest memory. Reads in bands 0..3 are redirected by addr_hi exactly as g_host_32bit does; writes
// there never land (g_host_w returns 0) and are not marked. A page the four probes or the full list cannot take is
// marked in the coarse 64 KiB bitset instead: the set stays a superset, with no loss.
#include "gpuc.h"
const char gpucRawpages[] =
  "#define RP_CAP 262144u\n"
  "#define RP_LIST 131072u\n"
  "#define RP_COARSE 260096u\n"
  "#define RP_MSK 653568u\n"        // MC2-WMARK-BYTE: 16-bit masks of 256 B blocks, two table entries per word
  "#define RP_SET_WORDS 784640u\n"
  "#define RP_HDR_WORDS 16u\n"
  "#define RP_ROW_AT 1569296u\n"     // MC2-CUTOVER WP3: the UAV row bitmap (8192 words) and its summary (8 words)
  "#define RP_ROW_WORDS 8192u\n"
  "#define RP_OPT 4096u\n"          // MC2-WP3b: the op-mask table (4096 x [row + 1, opmask]) after the row summary
  "inline ulong g_rp_slot(constant gpuEnv &w) { return ((constant ulong *)&w)[12]; }\n"
  "inline uint g_rp_page(ulong t, bool rd, constant gpuEnv &w) {\n"
  "#ifdef CODE\n"
  "  if ((t >> 40 & 0xfful) == 0xc5ul) return ~0u;\n"
  "#endif\n"
  "  t &= 0xfffffffffful;\n"
  "  uint band = uint(t >> 30);\n"
  "  if (band < 4u) {\n"
  "    if (!rd || t < 0x1000ul) return ~0u;\n"
  "    bool is_samp = (w.addr_hi[1] != 0u && w.pad1 != 0u && uint(t) >= w.pad1 && (uint(t) - w.pad1) < 0x10000u);\n"
  "    t |= ulong(is_samp ? w.addr_hi[1] : w.addr_hi[0]) << 32;\n"
  "    if ((t >> 40) != 0ul) return ~0u;\n"
  "    band = uint(t >> 30);\n"
  "  }\n"
  "  if ((band - 512u) >= 508u) return ~0u;\n"
  "  return uint((t - 0x8000000000ul) >> 12);\n"
  "}\n"
  // Insert: four straight-line probes (a probe loop here made the Apple GPU backend 1.8x slower on 8ae931bd: the
  // backend inlines the helper chain at every site); 1: present or inserted, 2: list full (key in the table, unlisted),
  // 0: occupied by another key. Not inserted (0 after 4 probes, or 2): the 64 KiB coarse bit (a superset, never fewer).
  "inline uint g_rp_try(device atomic_uint *b, uint key, uint i) {\n"
  "  device atomic_uint *tab = b + 2u;\n"
  "  uint v = atomic_load_explicit(&tab[i], memory_order_relaxed);\n"
  "  if (v == key) return 1u;\n"
  "  if (v != 0u) return 0u;\n"
  "  uint e = 0u;\n"
  "  if (atomic_compare_exchange_weak_explicit(&tab[i], &e, key, memory_order_relaxed, memory_order_relaxed)) {\n"
  "    uint c = atomic_fetch_add_explicit(&b[0], 1u, memory_order_relaxed);\n"
  "    if (c < RP_LIST) { atomic_store_explicit(&tab[RP_CAP + c], i, memory_order_relaxed); return 1u; }\n"
  "    return 2u;\n"
  "  }\n"
  "  return e == key ? 1u : 0u;\n"
  "}\n"
  // bits: the 256 B blocks of the page this access (or the group's lanes on it) wrote. Once the key is at index j, its
  // mask gains them (relaxed load first, fetch_or only if some are missing). A coarse page has no mask: whole.
  "__attribute__((noinline)) static void g_rp_set(uint pg, uint bits, uint set, constant gpuEnv &w) {\n"
  "  ulong s = g_rp_slot(w);\n"
  "  if (s == 0ul || pg >= 133169152u) return;\n"
  "  device atomic_uint *b = (device atomic_uint *)s + RP_HDR_WORDS + set * RP_SET_WORDS;\n"
  "  uint key = pg + 1u, i = (key * 0x9E3779B1u) >> 14, j = i;\n"
  "  uint r = g_rp_try(b, key, j);\n"
  "  if (r == 0u) { j = (i + 1u) & (RP_CAP - 1u); r = g_rp_try(b, key, j); }\n"
  "  if (r == 0u) { j = (i + 2u) & (RP_CAP - 1u); r = g_rp_try(b, key, j); }\n"
  "  if (r == 0u) { j = (i + 3u) & (RP_CAP - 1u); r = g_rp_try(b, key, j); }\n"
  "  if (r == 1u) {\n"
  "    device atomic_uint *mk = b + RP_MSK + (j >> 1);\n"
  "    uint mb = (bits & 0xffffu) << ((j & 1u) << 4);\n"
  "    if ((atomic_load_explicit(mk, memory_order_relaxed) & mb) != mb) atomic_fetch_or_explicit(mk, mb, memory_order_relaxed);\n"
  "    return;\n"
  "  }\n"
  "  atomic_fetch_add_explicit(&b[1], 1u, memory_order_relaxed);\n"
  "  device atomic_uint *cb = b + 2u + RP_CAP + RP_LIST;\n"
  "  uint q = pg >> 4, ci = q >> 5, cbit = 1u << (q & 31u);\n"
  "  if ((atomic_load_explicit(&cb[ci], memory_order_relaxed) & cbit) != 0u) return;\n"
  "  atomic_fetch_or_explicit(&cb[ci], cbit, memory_order_relaxed);\n"
  "  device atomic_uint *cs = cb + RP_COARSE;\n"
  "  uint g = ci >> 5, gb = 1u << (g & 31u);\n"
  "  if ((atomic_load_explicit(&cs[g >> 5], memory_order_relaxed) & gb) == 0u) atomic_fetch_or_explicit(&cs[g >> 5], gb, memory_order_relaxed);\n"
  "}\n"
  // Each access site is ONE call to a non-inlined function per kind, with no per-thread state. Inlined page work at
  // every site (r0, 1d51e0e) made the Apple GPU backend 1.7-14x slower (precompile 30x past worklist position ~770);
  // a per-thread memo kept inline (4c989a2) still cost 1.48x on the worst shader (8ae931bd, 4,449 sites); one call
  // per site: 1.20x backend, 1.12x front+back (07_RAWPAGES.md section 4). set: 0 R, 1 W. rd: the access is a read
  // (bands 0..3 redirect).
  // MC2-WMARK (07_RAWPAGES.md section 4.1): per-SIMD-group dedup. The lanes active here vote: those whose page equals
  // the first active lane's leave, and the first active lane of THAT branch (whose page is the broadcast value)
  // inserts it; one more round for a group spanning two pages; any lane still left inserts its own page. A lane only
  // skips inside a branch whose first lane inserts the same page, so divergence and partial groups lose nothing. RP_HP:
  // a fragment helper thread (its side effects may be discarded) never leads a vote; it inserts its own page.
  // MC2-WMARK-BYTE (section 5): the leader inserts the OR of the block bits of exactly the lanes in its branch (the
  // lanes on that page); the per-lane fallback inserts its own bits.
  "inline void g_rp_vote(uint pg, uint bits, uint set, constant gpuEnv &w) {\n"
  "  if (!RP_HP) {\n"
  "    uint l0 = simd_broadcast_first(pg);\n"
  "    if (pg == l0) { uint m = simd_or(bits); if (simd_is_first()) g_rp_set(l0, m, set, w); return; }\n"
  "    uint l1 = simd_broadcast_first(pg);\n"
  "    if (pg == l1) { uint m = simd_or(bits); if (simd_is_first()) g_rp_set(l1, m, set, w); return; }\n"
  "  }\n"
  "  g_rp_set(pg, bits, set, w);\n"
  "}\n"
  // The 256 B blocks [a >> 8, z >> 8] of a page (a, z: first and last byte offsets in it, a <= z < 4096).
  "inline uint g_rp_bits(uint a, uint z) { return (0xffffu >> (15u - (z >> 8))) & (0xffffu << (a >> 8)) & 0xffffu; }\n"
  "__attribute__((noinline)) static void g_rp_mark_at(ulong t, uint span, uint set, bool rd, constant gpuEnv &w) {\n"
  "  if (g_rp_slot(w) == 0ul) return;\n"
  "  uint p0 = g_rp_page(t, rd, w), a = uint(t) & 4095u, z = uint(t + ulong(span - 1u)) & 4095u;\n"
  "  uint p1 = g_rp_page(t + ulong(span - 1u), rd, w);\n"
  "  g_rp_vote(p0, g_rp_bits(a, p1 != p0 ? 4095u : z), set, w);\n"
  "  if (p1 != p0) g_rp_vote(p1, g_rp_bits(0u, z), set, w);\n"
  "}\n"
  "__attribute__((noinline)) static void g_rp_r(ulong t, uint span, constant gpuEnv &w) { g_rp_mark_at(t, span, 0u, true, w); }\n"
  "__attribute__((noinline)) static void g_rp_w(ulong t, uint span, constant gpuEnv &w) { g_rp_mark_at(t, span, 1u, false, w); }\n"
  "__attribute__((noinline)) static void g_rp_a(ulong t, uint span, constant gpuEnv &w) { g_rp_mark_at(t, span, 0u, false, w); g_rp_mark_at(t, span, 1u, false, w); }\n"
  // MC2-CUTOVER WP3 (13_CUTOVER r1 section 3, D-UAVDIRTY-RACE): a UAV store's view row goes to the slot of the ticket
  // running it as well as to the executor's global bitset (g_mark_uav: the old path's drain, unchanged), so a ticket's
  // rows are its own. The row word's bit, then its summary bit; no slot (NOSLOT): nothing (the ticket's rows are
  // unknown). The same first-lane dedup as g_mark_uav (_u: a uniform row, the first lane only).
  "__attribute__((noinline)) static void g_rp_row_at(uint row, constant gpuEnv &w) {\n"
  "  ulong s = g_rp_slot(w);\n"
  "  if (s == 0ul || row >= 262144u) return;\n"
  "  device atomic_uint *rw = (device atomic_uint *)s + RP_ROW_AT;\n"
  "  uint wi = row >> 5, bit = 1u << (row & 31u), g = wi >> 5, gb = 1u << (g & 31u);\n"
  "  if ((atomic_load_explicit(&rw[wi], memory_order_relaxed) & bit) == 0u) atomic_fetch_or_explicit(&rw[wi], bit, memory_order_relaxed);\n"
  "  device atomic_uint *sm = rw + RP_ROW_WORDS;\n"
  "  if ((atomic_load_explicit(&sm[g >> 5], memory_order_relaxed) & gb) == 0u) atomic_fetch_or_explicit(&sm[g >> 5], gb, memory_order_relaxed);\n"
  // MC2-WP3b: the op's bit in the row's op mask (xn_rawpages.c xnRpMarkRowOp). The env's second slot word is the op's
  // ordinal + 1 in its ticket; 0 (old mode, no op masks): no entry (the row reads all-ones). The entry is claimed by a
  // CAS loop (Metal's is weak: a spurious failure retries, so a row never gets two entries), four fixed probes, else
  // the overflow word.
  "  uint o = uint(((constant ulong *)&w)[13]);\n"
  "  if (o == 0u) return;\n"
  "  uint ob = 1u << min(o - 1u, 31u);\n"
  "  device atomic_uint *t = sm + 8u;\n"
  "  uint key = row + 1u, h = (key * 0x9E3779B1u) >> 20;\n"
  "  for (uint i = 0u; i < 4u; i++) {\n"
  "    uint e = (h + i) & (RP_OPT - 1u);\n"
  "    uint k = atomic_load_explicit(&t[2u * e], memory_order_relaxed);\n"
  "    while (k == 0u) { uint z = 0u; if (atomic_compare_exchange_weak_explicit(&t[2u * e], &z, key, memory_order_relaxed, memory_order_relaxed)) { k = key; break; } k = z; }\n"
  "    if (k != key) continue;\n"
  "    if ((atomic_load_explicit(&t[2u * e + 1u], memory_order_relaxed) & ob) != ob) atomic_fetch_or_explicit(&t[2u * e + 1u], ob, memory_order_relaxed);\n"
  "    return;\n"
  "  }\n"
  "  atomic_fetch_add_explicit(&t[2u * RP_OPT], 1u, memory_order_relaxed);\n"
  "}\n"
  "inline void g_rp_row(uint row, constant gpuEnv &w) { if (simd_is_first() || row != simd_broadcast_first(row)) g_rp_row_at(row, w); }\n"
  "inline void g_rp_row_u(uint row, constant gpuEnv &w) { if (simd_is_first()) g_rp_row_at(row, w); }\n"
  "inline void g_rp_flag(uint f, constant gpuEnv &w) {\n"
  "  ulong s = g_rp_slot(w);\n"
  "  if (s != 0ul) { device atomic_uint *h = (device atomic_uint *)s; if ((atomic_load_explicit(h, memory_order_relaxed) & f) != f) atomic_fetch_or_explicit(h, f, memory_order_relaxed); }\n"
  "}\n";

// Mark the raw access at `addr` (a Metal ulong expression) of `span` bytes (a uint expression): kind 'r' read, 'w'
// write, 'a' atomic (both sets; never redirected, as atomics use g_host_w). `cond` (may be NULL) guards it. `lane`:
// emitLane (vector code) or emit (scalar code). No-op unless the variant is on.
void rpMark(C *c, int lane, const char *cond, const char *addr, const char *span, char kind) {
  if (!c->rawpages) return;
  if (c->rawpages == 2) {  // writes only (XNATIVE_RAWPAGES=w): reads unmarked, an atomic marks its W page only
    if (kind == 'r') return;
    if (kind == 'a') kind = 'w';
  }
  c->usesRawMark = 1;
  const char *m = tmp(c, "g_rp_%c(%s, %s, WINDOW);", kind, addr, span);
  const char *s = cond ? tmp(c, "if (%s) %s", cond, m) : m;
  if (lane) emitLane(c, "%s", s);
  else emit(c, "%s", s);
}

// MC2-CUTOVER WP3: the UAV mark call of a store to view row `row` (image.c): the global mark `mu` and, with the
// variant on, the ticket's slot row too (needs the helpers above). Flag off: `mu` alone, so flag-off MSL is unchanged.
const char *rpUavMark(C *c, const char *mu, const char *row, int uniform) {
  if (!c->rawpages) return tmp(c, "%s(%s, env)", mu, row);
  c->usesRawMark = 1;
  return tmp(c, "%s(%s, env); g_rp_row%s(%s, env)", mu, row, uniform ? "_u" : "", row);
}

// HW-RT (mode 1): g_rt_fill_cand's one guest read, the 16-byte candidate meta at blas + (tp >> 3) << 6 + 0x30 (the
// Metal acceleration-structure traversal reads no guest memory), is marked inside the helper, which gets the env;
// its call sites pass it. Any other mode returns `s` itself, so flag-off MSL is unchanged.
static const char *rpReplace(C *c, const char *s, const char *from, const char *to) {
  const char *at = strstr(s, from);
  if (!at) return s;
  return tmp(c, "%.*s%s%s", (int)(at - s), s, to, at + strlen(from));
}
// MC2-RT-GPU: with the read-through variant the same read gets its check (g_rx_bvh, A-BVH-NOT-TWIN) the same way.
const char *rpRt(C *c, const char *s) {
  const int rp = c->rawpages == 1, rx = c->readthrough && !c->rxCount && (!c->rxKinds || (c->rxKinds & RX_K_BVH));
  if (!rp && !rx) return s;
  const char *r = rpReplace(c, s, "constant ulong *win, uint flags0,", "constant ulong *win, constant gpuEnv &rp_env_, uint flags0,");
  r = rpReplace(c, r, "      mw = *(const device uint4 *)(addr + win[uint(addr >> 30)]);\n",
                tmp(c, "      mw = *(const device uint4 *)(addr + win[uint(addr >> 30)]);\n%s%s",
                    rp ? "      g_rp_r(addr, 16u, rp_env_);\n" : "", rx ? "      g_rx_bvh(addr, 16u, rp_env_);\n" : ""));
  const char *r2 = rpReplace(c, r, "bvh_win_, ", "bvh_win_, env, ");
  if (r2 != r) { if (rp) c->usesRawMark = 1; if (rx) c->usesRx = 1; }
  return r2;
}
