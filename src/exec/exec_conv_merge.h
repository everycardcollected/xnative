// exec_conv_merge.h: pure helpers of the upload path (exec_metal.m t_jobs_live), shared with tests/unit/test_conv_merge.c.
// 1. execConvRunEnd, the run scan. A run is a maximal sequence of jobs of one direction, at most `group_max` long, within the scratch
//    cap, in which no job overlaps an earlier one. It is encoded as one compute wave (one tex_convert_batch dispatch), one Dispatch->Blit
//    barrier, then one blit wave. Merging on raises the per-run cap from max_conv_scratch to the 2x ping-pong budget and ends a
//    run at an upload whose storage root is shared with an earlier job through a different handle, so the run barrier orders the two
//    blits instead of letting them race.
// 2. execConvMergeTry, merging within a run. An upload whose destination rect abuts the open group's rect on the same (texture, level,
//    slice, plane), with the same kernel, block, `whole`, exact-piece and partial-row (LROW) bits, joins the group; so a group's sparse
//    residency is execUploadSparseRect of its lead. The group converts into one scratch image (row pitch = group width in blocks; each
//    member's TexBatchItem.rows points at its offset, TexBatchItem.pad carries the pitch), is preserved by one to_buffer (partial rects)
//    and lands with one blit.
// Byte-exact: abutting rects, unclipped on the shared edge, are exactly the merged rect, and every member texel sits at the same scratch
// row/column it would have in its own image, shifted by its offset.
#pragma once
#include <stdint.h>
#include <string.h>
#include "gpu_abi.h"
#include "exec_upload.h"
#include "tex.h"

// 0 for the direct buffer->texture fast path.
static inline uint64_t execConvJobScratchBytes(const GpuConvertJob *x, int use_batch_conv) {
  if (x->kernel > 7u) return 0ull;
  uint64_t elem_bytes = 1ull << x->kernel;
  uint64_t w = x->param[7] & 65535u, h = x->param[7] >> 16;
  if (use_batch_conv && (x->param[0] & 255u) == 255u && (x->param[5] & 1u) && x->param[2] == 0u && w > 0 && h > 0) {
    uint32_t bw = (x->param[0] >> 13) & 31u, pitch = x->param[1];
    uint32_t x0 = x->param[6] & 65535u, y0 = x->param[6] >> 16;
    int64_t base = (int64_t)(((uint64_t)x->param[4] << 32) | (uint64_t)x->param[3]);
    int64_t at0 = base + (int64_t)((((uint64_t)y0 * pitch) + (x0 >> bw)) << 8) + (int64_t)((uint64_t)(x0 & ((1u << bw) - 1u)) * elem_bytes);
    uint64_t drow = (h > 1u) ? ((uint64_t)pitch << 8) : (w * elem_bytes);
    uint64_t dimg = drow * h;
    if (at0 >= 0 && (uint64_t)at0 <= x->bytes && drow >= w * elem_bytes && (drow % elem_bytes) == 0 &&
        dimg <= x->bytes - (uint64_t)at0 && (((x->va + (uint64_t)at0) & (elem_bytes - 1ull)) == 0ull))
      return 0ull;
  }
  uint64_t b = (w * h) << x->kernel;
  return (b + 255ull) & ~255ull;
}
// One run may use `max_conv_scratch` (baseline) or the whole ping-pong budget (merge on). 0: unlimited.
static inline uint64_t execConvRunCap(int merge_on, uint64_t max_conv_scratch) {
  return (merge_on && max_conv_scratch) ? 2ull * max_conv_scratch : max_conv_scratch;
}

// May b's destination (or, for exports, guest bytes) intersect a's?
static inline int execConvOverlap(const GpuConvertJob *a, const GpuConvertJob *b) {
  if (a->va < b->va + b->bytes && b->va < a->va + a->bytes && a->to_title)
    return !texSeparateVolumeSlices(a, b);
  if (a->texture != b->texture || a->level != b->level || a->slice != b->slice || (a->param[5] >> 1 & 3) != (b->param[5] >> 1 & 3) || a->to_title) return 0;
  uint32_t ax = a->param[6] & 65535, ay = a->param[6] >> 16, bx = b->param[6] & 65535, by = b->param[6] >> 16;
  return ax < bx + (b->param[7] & 65535) && bx < ax + (a->param[7] & 65535) && ay < by + (b->param[7] >> 16) && by < ay + (a->param[7] >> 16);
}
// Storage roots seen in a run (a filter; a collision selects the exact scan).
typedef struct { uint64_t bits[16]; } ExecConvRootSet;
static inline int execConvRootMaySee(ExecConvRootSet *s, uint32_t root) {
  uint32_t slot = (root * 2654435761u) >> 22; // 10 bits
  uint64_t mask = 1ull << (slot & 63u), *word = &s->bits[slot >> 6];
  int seen = (*word & mask) != 0;
  *word |= mask;
  return seen;
}
// 1: job k shares its storage root with an earlier job m of the run [i, k) through a different handle.
static inline int execConvRootHazard(ExecConvRootSet *s, const GpuConvertJob *j, const uint32_t *root, uint32_t i, uint32_t k) {
  if (!execConvRootMaySee(s, root[k])) return 0;
  for (uint32_t m = i; m < k; m++)
    if (root[m] == root[k] && j[m].texture != j[k].texture) return 1;
  return 0;
}

typedef struct {
  uint64_t run_scratch;   // the run's scratch estimate (the ping-pong window check)
  uint32_t cap_splits_avoided; // merge on: where the 1x cap would have ended a run inside this one
  uint8_t why;            // what ended it (EXEC_CONV_END_*)
} ExecConvRun;
enum { EXEC_CONV_END_LAST = 0, EXEC_CONV_END_GROUP, EXEC_CONV_END_DIR, EXEC_CONV_END_CAP, EXEC_CONV_END_OVERLAP, EXEC_CONV_END_ALIAS };
// The run that starts at i: returns its end k. root == NULL (merge off): the plain scan, with run_cap = max_conv_scratch. base_cap: the
// baseline cap, for the cap_splits_avoided statistic only.
static inline uint32_t execConvRunEnd(const GpuConvertJob *j, uint32_t i, uint32_t n, uint32_t group_max, int use_batch_conv,
                                      uint64_t run_cap, uint64_t base_cap, const uint32_t *root, ExecConvRun *out) {
  ExecUploadSet seen = {{0}};
  ExecConvRootSet rs = {{0}};
  execUploadMayOverlap(&seen, &j[i]);
  if (root) (void)execConvRootMaySee(&rs, root[i]);
  uint64_t run_scratch = execConvJobScratchBytes(&j[i], use_batch_conv), vrun = run_scratch;
  uint32_t avoided = 0, k;
  uint8_t why = EXEC_CONV_END_LAST;
  for (k = i + 1; k < n; k++) {
    if (k - i >= group_max) { why = EXEC_CONV_END_GROUP; break; }
    if (j[k].to_title != j[i].to_title) { why = EXEC_CONV_END_DIR; break; }
    uint64_t jb = execConvJobScratchBytes(&j[k], use_batch_conv);
    if (run_cap && run_scratch > 0 && run_scratch + jb > run_cap) { why = EXEC_CONV_END_CAP; break; }
    int apart = 0;
    if (execUploadMayOverlap(&seen, &j[k])) {
      for (uint32_t m = i; m < k && !apart; m++) apart = execConvOverlap(&j[m], &j[k]);
    }
    if (apart) { why = EXEC_CONV_END_OVERLAP; break; }
    if (root && !j[k].to_title && execConvRootHazard(&rs, j, root, i, k)) { why = EXEC_CONV_END_ALIAS; break; }
    run_scratch += jb;
    if (base_cap && run_cap > base_cap && vrun > 0 && vrun + jb > base_cap) { avoided++; vrun = jb; }
    else vrun += jb;
  }
  if (out) { out->run_scratch = run_scratch; out->cap_splits_avoided = avoided; out->why = why; }
  return k;
}

// The same scans in linear time. Two uploads can only overlap or shadow each other on the same (texture, level, slice), so each job is
// compared with the earlier (run scan) or later (dedup) jobs of its bucket alone. A bucket may mix keys: the pair tests check the full
// key. Results equal the plain scans' (test_conv_merge compares them). Slots carry a generation, so starting a scan does not clear the
// tables. Calls of under EXEC_SCAN_MIN jobs keep the plain scan.
enum { EXEC_SCAN_SLOTS = 8192u, EXEC_SCAN_JOBS = 4096u, EXEC_SCAN_MIN = 48u };
typedef struct { uint32_t gen, head; } ExecConvScanKey;                       // head: 1 + a job index (0: none)
typedef struct { uint32_t gen, root, tex, near_, other; } ExecConvScanRoot;   // see execConvScanAlias
typedef struct {
  uint32_t gen;
  ExecConvScanKey key[EXEC_SCAN_SLOTS];
  ExecConvScanRoot root[EXEC_SCAN_SLOTS];
  uint32_t next[EXEC_SCAN_JOBS];
} ExecConvScan;
static inline void execConvScanBegin(ExecConvScan *s) {
  if (++s->gen == 0u) { memset(s, 0, sizeof *s); s->gen = 1u; }
}
static inline uint32_t *execConvScanHead(ExecConvScan *s, const GpuConvertJob *x) {
  uint32_t h = (x->texture * 2654435761u) ^ ((uint32_t)x->level * 0x9e3779b1u + (uint32_t)x->slice * 0x85ebca6bu);
  ExecConvScanKey *k = &s->key[(h ^ (h >> 15)) & (EXEC_SCAN_SLOTS - 1u)];
  if (k->gen != s->gen) { k->gen = s->gen; k->head = 0u; }
  return &k->head;
}
// At most EXEC_SCAN_JOBS roots enter a table of twice that many slots, so the probe ends. *fresh: root not seen before.
static inline ExecConvScanRoot *execConvScanRootAt(ExecConvScan *s, uint32_t root, int *fresh) {
  uint32_t at = (root * 2654435761u) >> 19;   // 13 bits
  while (s->root[at].gen == s->gen && s->root[at].root != root) at = (at + 1u) & (EXEC_SCAN_SLOTS - 1u);
  ExecConvScanRoot *r = &s->root[at];
  *fresh = r->gen != s->gen;
  if (*fresh) *r = (ExecConvScanRoot){s->gen, root, 0u, UINT32_MAX, UINT32_MAX};
  return r;
}
// Jobs arrive in descending index order. Returns the nearest later job on the same root through a different handle
// (UINT32_MAX: none), then adds job i. near_: the nearest later job, whose handle is tex; other: the nearest one after it
// with another handle.
static inline uint32_t execConvScanAlias(ExecConvScan *s, uint32_t root, uint32_t tex, uint32_t i) {
  int fresh;
  ExecConvScanRoot *r = execConvScanRootAt(s, root, &fresh);
  if (fresh) { r->tex = tex; r->near_ = i; return UINT32_MAX; }
  if (r->tex == tex) { r->near_ = i; return r->other; }
  const uint32_t at = r->near_;
  r->other = at; r->tex = tex; r->near_ = i;
  return at;
}
static inline uint32_t execConvRunEndEx(ExecConvScan *s, const GpuConvertJob *j, uint32_t i, uint32_t n, uint32_t group_max,
                                        int use_batch_conv, uint64_t run_cap, uint64_t base_cap, const uint32_t *root,
                                        ExecConvRun *out) {
  // Exports compare guest byte ranges, not keys: they keep the plain scan.
  if (!s || n - i < EXEC_SCAN_MIN || group_max > EXEC_SCAN_JOBS || j[i].to_title)
    return execConvRunEnd(j, i, n, group_max, use_batch_conv, run_cap, base_cap, root, out);
  execConvScanBegin(s);
  *execConvScanHead(s, &j[i]) = 1u;
  s->next[0] = 0u;
  int fresh;
  if (root) execConvScanRootAt(s, root[i], &fresh)->tex = j[i].texture;
  uint64_t run_scratch = execConvJobScratchBytes(&j[i], use_batch_conv), vrun = run_scratch;
  uint32_t avoided = 0, k;
  uint8_t why = EXEC_CONV_END_LAST;
  for (k = i + 1; k < n; k++) {
    if (k - i >= group_max) { why = EXEC_CONV_END_GROUP; break; }
    if (j[k].to_title != j[i].to_title) { why = EXEC_CONV_END_DIR; break; }
    const uint64_t jb = execConvJobScratchBytes(&j[k], use_batch_conv);
    if (run_cap && run_scratch > 0 && run_scratch + jb > run_cap) { why = EXEC_CONV_END_CAP; break; }
    uint32_t *head = execConvScanHead(s, &j[k]);
    int apart = 0;
    for (uint32_t m = *head; m && !apart; m = s->next[m - 1u]) apart = execConvOverlap(&j[i + m - 1u], &j[k]);
    if (apart) { why = EXEC_CONV_END_OVERLAP; break; }
    if (root) {   // every earlier job of the run on this root used one handle: a second one would have ended the run
      ExecConvScanRoot *r = execConvScanRootAt(s, root[k], &fresh);
      if (fresh) r->tex = j[k].texture;
      else if (r->tex != j[k].texture) { why = EXEC_CONV_END_ALIAS; break; }
    }
    s->next[k - i] = *head;
    *head = k - i + 1u;
    run_scratch += jb;
    if (base_cap && run_cap > base_cap && vrun > 0 && vrun + jb > base_cap) { avoided++; vrun = jb; }
    else vrun += jb;
  }
  if (out) { out->run_scratch = run_scratch; out->cap_splits_avoided = avoided; out->why = why; }
  return k;
}

typedef struct {
  uint32_t ok;              // eligible: upload, scratch path (not direct), w and h > 0, batch kernel, plain 2D/3D colour/BC
  uint32_t tex, level, slice, plane, whole, kernel, block;
  uint32_t x0, y0, w, h;    // the rect, in blocks
  uint32_t sw, sh;          // its Region size in texels (clipped to the level)
} ExecConvMergeJob;
typedef struct {
  ExecConvMergeJob g;       // the merged rect (x0, y0 of the lead; w, h, sw, sh of the union)
  uint32_t lead, n;         // the lead's run index; members
} ExecConvMergeGroup;
static inline ExecConvMergeJob execConvMergeJobOf(const GpuConvertJob *x, uint32_t block, uint32_t sw, uint32_t sh, uint32_t ok) {
  return (ExecConvMergeJob){ok && (x->param[7] & 65535u) && (x->param[7] >> 16) && !x->to_title, x->texture, x->level, x->slice,
                            (x->param[5] >> 1) & 3u, x->param[5] & (1u | EXEC_CONV_P5_LBLOCK | EXEC_CONV_P5_LROW), x->kernel, block,
                            x->param[6] & 65535u, x->param[6] >> 16, x->param[7] & 65535u, x->param[7] >> 16, sw, sh};
}
static inline void execConvMergeStart(ExecConvMergeGroup *g, uint32_t lead, const ExecConvMergeJob *j) { g->g = *j; g->lead = lead; g->n = 1; }
// 1: j joins g (its block offset inside the group's image in *ox, *oy). The shared edge must be unclipped so the union of the Regions is
// exactly the merged Region. Any of the 4 edges may abut. When a reverse-order join shifts g->g.x0 / g->g.y0 left or up, every member's
// final block offset inside the group's scratch image is (member.x0 - g->g.x0, member.y0 - g->g.y0) (execConvMergeMemberOx /
// execConvMergeMemberOy).
static inline int execConvMergeTry(ExecConvMergeGroup *g, const ExecConvMergeJob *j, uint32_t *ox, uint32_t *oy) {
  const ExecConvMergeJob *a = &g->g;
  if (!g->n || !a->ok || !j->ok || a->tex != j->tex || a->level != j->level || a->slice != j->slice || a->plane != j->plane ||
      a->whole != j->whole || a->kernel != j->kernel || a->block != j->block || !a->block)
    return 0;
  // Right-of: j abuts a's right edge (a's right edge unclipped)
  if (j->y0 == a->y0 && j->h == a->h && j->x0 == a->x0 + a->w && a->sw == a->w * a->block && j->sh == a->sh &&
      a->w + j->w <= 65535u) {
    *ox = a->w; *oy = 0;
    g->g.w += j->w; g->g.sw += j->sw; g->n++;
    return 1;
  }
  // Below-of: j abuts a's bottom edge (a's bottom edge unclipped)
  if (j->x0 == a->x0 && j->w == a->w && j->y0 == a->y0 + a->h && a->sh == a->h * a->block && j->sw == a->sw &&
      a->h + j->h <= 65535u) {
    *ox = 0; *oy = a->h;
    g->g.h += j->h; g->g.sh += j->sh; g->n++;
    return 1;
  }
  // Left-of: j abuts a's left edge (j's right edge unclipped; a's right edge may be clipped)
  if (j->y0 == a->y0 && j->h == a->h && j->x0 + j->w == a->x0 && j->sw == j->w * j->block && j->sh == a->sh &&
      a->w + j->w <= 65535u) {
    *ox = 0; *oy = 0;
    g->g.x0 = j->x0; g->g.w += j->w; g->g.sw += j->sw; g->n++;
    return 1;
  }
  // Above-of: j abuts a's top edge (j's bottom edge unclipped; a's bottom edge may be clipped)
  if (j->x0 == a->x0 && j->w == a->w && j->y0 + j->h == a->y0 && j->sh == j->h * j->block && j->sw == a->sw &&
      a->h + j->h <= 65535u) {
    *ox = 0; *oy = 0;
    g->g.y0 = j->y0; g->g.h += j->h; g->g.sh += j->sh; g->n++;
    return 1;
  }
  return 0;
}
static inline uint32_t execConvMergeMemberOx(const GpuConvertJob *member, uint32_t group_x0) {
  return (member->param[6] & 65535u) - group_x0;
}
static inline uint32_t execConvMergeMemberOy(const GpuConvertJob *member, uint32_t group_y0) {
  return (member->param[6] >> 16) - group_y0;
}
// Keyed merge groups (XNATIVE_CONV_COALESCE). Up to EXEC_CONV_KEYED_MAX groups stay open in a run, one per recent (texture, level, slice,
// plane) key; a job joins the first open group it abuts (execConvMergeTry's rules), else leads a new one (replacing the oldest open group
// when full: it stays a finished group). Within a run no two jobs overlap (execConvRunEnd), so a group's members tile exactly its merged
// rect whatever their order in the run.
enum { EXEC_CONV_KEYED_MAX = 32 };
typedef struct {
  ExecConvMergeGroup g[EXEC_CONV_KEYED_MAX];
  uint32_t n, next, last_lead;
} ExecConvMergeKeyed;
static inline void execConvMergeKeyedReset(ExecConvMergeKeyed *k) { k->n = 0; k->next = 0; k->last_lead = UINT32_MAX; }
static inline ExecConvMergeGroup *execConvMergeKeyedTry(ExecConvMergeKeyed *k, const ExecConvMergeJob *j, uint32_t *ox, uint32_t *oy) {
  if (!j->ok) return NULL;
  for (uint32_t i = 0; i < k->n; i++)
    if (execConvMergeTry(&k->g[i], j, ox, oy)) return &k->g[i];
  return NULL;
}
static inline void execConvMergeKeyedStart(ExecConvMergeKeyed *k, uint32_t lead, const ExecConvMergeJob *j) {
  uint32_t at;
  if (k->n < EXEC_CONV_KEYED_MAX) at = k->n++;
  else { at = k->next; k->next = (k->next + 1u) % EXEC_CONV_KEYED_MAX; }
  execConvMergeStart(&k->g[at], lead, j);
  k->last_lead = lead;
}
// A member's byte offset inside its group's image (tex_convert_batch: rows + ((gy * pitch + gx) << ksh)).
static inline uint64_t execConvMergeRowsOff(uint32_t ox, uint32_t oy, uint32_t pitch_blocks, uint32_t ksh) {
  return (((uint64_t)oy * pitch_blocks) + ox) << ksh;
}

// Dedup of shadowed and duplicate uploads in a batch. Does later upload `b` cover earlier upload `a`'s sparse residency / zero-clear
// rectangle (execUploadSparseRect)? Both target the same (texture, level, slice, plane). Coordinates scale linearly with `block`, so
// testing with block = 1 is enough.
static inline int execConvSparseRectCovers(const GpuConvertJob *b, const GpuConvertJob *a) {
  uint32_t ax = a->param[6] & 65535u, ay = a->param[6] >> 16, aw = a->param[7] & 65535u, ah = a->param[7] >> 16;
  uint32_t bx = b->param[6] & 65535u, by = b->param[6] >> 16, bw = b->param[7] & 65535u, bh = b->param[7] >> 16;
  (void)execUploadSparseRect(a, 1u, &ax, &ay, &aw, &ah);
  (void)execUploadSparseRect(b, 1u, &bx, &by, &bw, &bh);
  return bx <= ax && by <= ay &&
         (uint64_t)bx + bw >= (uint64_t)ax + aw &&
         (uint64_t)by + bh >= (uint64_t)ay + ah;
}
// 1: later upload `b` completely shadows earlier upload `a` on the same (texture, level, slice, plane):
// - exact duplicate (memcmp == 0), OR
// - `b` is a whole-rect overwrite (param[5] & 1), `b`'s block rect covers `a`'s, AND when `a` carries
// EXEC_CONV_P5_LBLOCK / EXEC_CONV_P5_LROW, `b`'s sparse residency rect also covers `a`'s.
// `ignore_sparse` is for unit tests (0 in production).
static inline int execConvUploadShadowedBy(const GpuConvertJob *a, const GpuConvertJob *b, int ignore_sparse) {
  if (a->to_title || b->to_title || a->src_kind != GPU_CONV_SRC_GUEST || b->src_kind != GPU_CONV_SRC_GUEST) return 0;
  if (a->kernel > 7u || b->kernel > 7u) return 0;
  if (a->texture != b->texture || a->level != b->level || a->slice != b->slice) return 0;
  if (((a->param[5] >> 1) & 3u) != ((b->param[5] >> 1) & 3u)) return 0;
  if (memcmp(a, b, sizeof *a) == 0) return 1;
  if (!(b->param[5] & 1u)) return 0;
  uint32_t ax = a->param[6] & 65535u, ay = a->param[6] >> 16, aw = a->param[7] & 65535u, ah = a->param[7] >> 16;
  uint32_t bx = b->param[6] & 65535u, by = b->param[6] >> 16, bw = b->param[7] & 65535u, bh = b->param[7] >> 16;
  if (!aw || !ah || !bw || !bh) return 0;
  if (!(bx <= ax && by <= ay && bx + bw >= ax + aw && by + bh >= ay + ah)) return 0;
  if (!ignore_sparse && ((a->param[5] & (EXEC_CONV_P5_LBLOCK | EXEC_CONV_P5_LROW)) != 0u)) {
    if (!execConvSparseRectCovers(b, a)) return 0;
  }
  return 1;
}
// Mark earlier uploads in j[0..n) that are completely shadowed by a later surviving upload in the same contiguous
// plain-upload segment (never crossing a writeback, non-guest job, or different-handle alias on the same storage root;
// an exact-dup of a partial upload also never crosses an intervening overlapping upload). Sets drop_mask[i] = 1 for
// dropped jobs, 0 for kept jobs; returns the number of dropped jobs (0 = fast-out, no copy needed).
static inline uint32_t execConvDedupMask(const GpuConvertJob *j, uint32_t n, const uint32_t *roots,
                                         uint8_t *drop_mask, int ignore_sparse) {
  if (!n || !drop_mask) return 0;
  memset(drop_mask, 0, n);
  if (n < 2u) return 0;
  ExecUploadSet seen = {{0}};
  uint32_t seg_end = n, ndropped = 0;
  for (uint32_t idx = n; idx > 0u; idx--) {
    const uint32_t i = idx - 1u;
    const GpuConvertJob *a = &j[i];
    if (a->to_title || a->src_kind != GPU_CONV_SRC_GUEST || a->kernel > 7u) {
      memset(&seen, 0, sizeof seen);
      seg_end = i;
      continue;
    }
    const uint32_t slot = (a->texture * 97u + a->level * 31u + a->slice) & 1023u;
    const uint64_t mask = 1ull << (slot & 63u);
    const int may_have_later = (seen.bits[slot >> 6] & mask) != 0;
    if (may_have_later) {
      int had_overlap = 0;
      for (uint32_t m = i + 1u; m < seg_end; m++) {
        if (roots && roots[m] == roots[i] && j[m].texture != a->texture) break;   // different-handle alias barrier
        if (!drop_mask[m] && execConvUploadShadowedBy(a, &j[m], ignore_sparse)) {
          if ((j[m].param[5] & 1u) || !had_overlap) {
            drop_mask[i] = 1u;
            ndropped++;
            break;
          }
        }
        if (!drop_mask[m] && execConvOverlap(a, &j[m])) had_overlap = 1;
      }
    }
    if (!drop_mask[i]) seen.bits[slot >> 6] |= mask;
  }
  return ndropped;
}
// ExecConvDedupMask in linear time (see ExecConvScan). s == NULL, or a call too small or too large: the plain scan.
static inline uint32_t execConvDedupMaskEx(ExecConvScan *s, const GpuConvertJob *j, uint32_t n, const uint32_t *roots,
                                           uint8_t *drop_mask, int ignore_sparse) {
  if (!s || n < EXEC_SCAN_MIN || n > EXEC_SCAN_JOBS || !drop_mask) return execConvDedupMask(j, n, roots, drop_mask, ignore_sparse);
  memset(drop_mask, 0, n);
  execConvScanBegin(s);
  uint32_t ndropped = 0;
  for (uint32_t i = n; i-- > 0u;) {
    const GpuConvertJob *a = &j[i];
    if (a->to_title || a->src_kind != GPU_CONV_SRC_GUEST || a->kernel > 7u) {
      execConvScanBegin(s);   // a new segment: nothing later is visible to earlier jobs
      continue;
    }
    const uint32_t stop = roots ? execConvScanAlias(s, roots[i], a->texture, i) : UINT32_MAX;   // different-handle alias barrier
    uint32_t *head = execConvScanHead(s, a);
    int had_overlap = 0;
    for (uint32_t m1 = *head; m1 && m1 - 1u < stop; m1 = s->next[m1 - 1u]) {   // kept later jobs, nearest first
      const GpuConvertJob *b = &j[m1 - 1u];
      if (execConvUploadShadowedBy(a, b, ignore_sparse) && ((b->param[5] & 1u) || !had_overlap)) {
        drop_mask[i] = 1u;
        ndropped++;
        break;
      }
      if (execConvOverlap(a, b)) had_overlap = 1;
    }
    if (!drop_mask[i]) { s->next[i] = *head; *head = i + 1u; }
  }
  return ndropped;
}
// In-place compactor for tests (callers with const input use execConvDedupMask + compact when > 0).
static inline uint32_t execConvDedupCompact(GpuConvertJob *j, uint32_t n, uint32_t *roots, int ignore_sparse,
                                            uint32_t *dropped_out) {
  if (dropped_out) *dropped_out = 0;
  if (n < 2u) return n;
  uint8_t stack_mask[512];
  uint8_t *mask = n <= 512u ? stack_mask : (uint8_t *)malloc(n);
  if (!mask) return n;
  const uint32_t nd = execConvDedupMask(j, n, roots, mask, ignore_sparse);
  if (dropped_out) *dropped_out = nd;
  uint32_t out = n;
  if (nd) {
    out = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (mask[i]) continue;
      if (out != i) {
        j[out] = j[i];
        if (roots) roots[out] = roots[i];
      }
      out++;
    }
  }
  if (mask != stack_mask) free(mask);
  return out;
}

// Skips the VIS barrier between two consecutive pure guest->texture t_jobs_live calls in one open compute encoder. Tracks the storage
// roots written and the private scratch cursor. The barrier is skipped only when the next call's destination roots are disjoint from the
// chain and no other op, barrier, encoder change or scratch allocation came between. d->want stays armed at every call's exit, so any
// other consumer (draw, dispatch, copy, writeback, overlapping upload, shut) still gets its full VIS barrier.
enum { EXEC_TJ_CHAIN_HCAP = 4096u, EXEC_TJ_CHAIN_MAX_ROOTS = 2048u };
typedef struct {
  int active;
  int any_scratch;
  uint64_t last_seq;
  uint64_t saved_at;
  uint64_t saved_used;
  uint64_t cur_at;
  uint64_t cur_used;
  uint64_t scratch_used;
  uint32_t nused;
  uint32_t hroot[EXEC_TJ_CHAIN_HCAP];
  uint32_t hused[EXEC_TJ_CHAIN_MAX_ROOTS];
} ExecTjChain;

static inline void execTjChainReset(ExecTjChain *c) {
  if (!c) return;
  for (uint32_t k = 0; k < c->nused; k++) c->hroot[c->hused[k]] = 0u;
  c->nused = 0u;
  c->active = 0;
  c->any_scratch = 0;
  c->scratch_used = 0ull;
}

static inline int execTjChainHasRoot(const ExecTjChain *c, uint32_t root) {
  if (!root) return 1; // an unknown root always breaks the chain
  uint32_t s = (root * 2654435761u) & (EXEC_TJ_CHAIN_HCAP - 1u);
  while (c->hroot[s]) {
    if (c->hroot[s] == root) return 1;
    s = (s + 1u) & (EXEC_TJ_CHAIN_HCAP - 1u);
  }
  return 0;
}

static inline int execTjChainCanRewindScratch(const ExecTjChain *c, uint64_t cur_at, uint64_t cur_used) {
  return (c && c->active && c->any_scratch && cur_at == c->cur_at && cur_used == c->cur_used) ? 1 : 0;
}

static inline int execTjChainCanChain(const ExecTjChain *c, int conv_merge, int max_barriers, int has_enc,
                                      uint64_t enc_seq, uint64_t scratch_at, uint64_t scratch_used,
                                      int prev_dirty_any, int war_or_scoped_any,
                                      const GpuConvertJob *j, const uint32_t *roots, uint32_t n) {
  if (!c || !c->active || !conv_merge || max_barriers || !has_enc || !j || !roots || !n) return 0;
  if (enc_seq != c->last_seq) return 0;
  if (scratch_at != c->cur_at || scratch_used != c->cur_used) return 0;
  if (prev_dirty_any || war_or_scoped_any) return 0;
  if (c->nused >= EXEC_TJ_CHAIN_MAX_ROOTS) return 0;
  for (uint32_t m = 0; m < n; m++) {
    if (j[m].to_title || j[m].src_kind != GPU_CONV_SRC_GUEST) return 0;
    if (execTjChainHasRoot(c, roots[m])) return 0;
  }
  return 1;
}

static inline void execTjChainRecord(ExecTjChain *c, uint64_t enc_seq,
                                     uint64_t saved_at, uint64_t saved_used,
                                     uint64_t cur_at, uint64_t cur_used,
                                     uint64_t scratch_used, int any_scratch,
                                     const uint32_t *roots, uint32_t n) {
  if (!c || !roots) return;
  for (uint32_t m = 0; m < n; m++) {
    const uint32_t r = roots[m];
    if (!r) { execTjChainReset(c); return; }
    uint32_t s = (r * 2654435761u) & (EXEC_TJ_CHAIN_HCAP - 1u);
    while (c->hroot[s] && c->hroot[s] != r) s = (s + 1u) & (EXEC_TJ_CHAIN_HCAP - 1u);
    if (!c->hroot[s]) {
      if (c->nused >= EXEC_TJ_CHAIN_MAX_ROOTS) { execTjChainReset(c); return; }
      c->hroot[s] = r;
      c->hused[c->nused++] = s;
    }
  }
  c->active = 1;
  c->last_seq = enc_seq;
  c->saved_at = saved_at;
  c->saved_used = saved_used;
  c->cur_at = cur_at;
  c->cur_used = cur_used;
  c->scratch_used = scratch_used;
  c->any_scratch = any_scratch ? 1 : 0;
}
