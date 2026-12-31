// exec_upload.h: rules shared by the upload encoder and its CPU tests.
#pragma once
#include "gpu_abi.h"
#include "mem.h"
#include <string.h>

// Within an upload run the only possible overlap is on the same destination
// subresource. A collision merely selects the full rectangle test. Exports
// can intersect through guest bytes regardless of texture identity.
typedef struct { uint64_t bits[16]; } ExecUploadSet;

static inline int execUploadMayOverlap(ExecUploadSet *set, const GpuConvertJob *job) {
  if (job->to_title) return 1;
  uint32_t slot = (job->texture * 97u + job->level * 31u + job->slice) & 1023u;
  uint64_t mask = 1ull << (slot & 63u);
  uint64_t *word = &set->bits[slot >> 6];
  int seen = (*word & mask) != 0;
  *word |= mask;
  return seen;
}

// One group can cover four 8x8 quadrants if all 256 blocks are present
// and share a single tile index. The shader still clips each byte address
// independently against the import range, including partially updated tiles.
static inline int execUploadQuad(const GpuConvertJob *job) {
  const uint32_t *p = job->param;
  if (job->to_title || job->src_kind != GPU_CONV_SRC_GUEST || !(p[5] & 16u) ||
      (job->kernel != 3 && job->kernel != 4) || (p[0] & 255u) == 255u) return 0;
  return ((p[0] >> 13) & 31u) >= 4 && ((p[0] >> 18) & 15u) >= 4 &&
         !((p[2] | p[6] | p[7]) & 0x000f000fu);
}

// param[5] bits: 1 whole, 2 | 4 plane, 8 volume, 16 BC block, 32 LBLOCK, 64 LROW.
// LBLOCK (include/xn_ra.h XN_CONV_P5_LBLOCK) marks an exact BC import piece: a partial upload whose bytes are an exact rectangle (part of
// a 64 KiB layout block, a 64 / 128 / 256 KiB piece of a mode 31 512 KiB block, or whole blocks of one row) is cropped to that rectangle
// with whole = 1. Its sparse residency must stay the uncropped job's: execUploadSparseRect widens the pixel rect [*px, *px + *pw) x [*py,
// *py + *ph) to its enclosing layout blocks (`block` texels per element side; the sparse pool clips to the level) and returns whole_write
// 0, so the same tiles are mapped, cleared and marked written. This holds for a merge group of such jobs too: the enclosing blocks of the
// union are the union of each member's. Any other job: its rect and whole bit unchanged.
// LROW (with LBLOCK; include/xn_ra.h XN_CONV_P5_LROW) marks a partial-row piece of a split multi-row job, whose uncropped rect is the
// level's full width across rows r0..r1: its rect further widens to x = 0 .. pitch (param[1]) layout blocks, at least the level width.
// The merge key includes LROW, so a merge group's full-width rows are the union of its members'.
#define EXEC_CONV_P5_LBLOCK 32u
#define EXEC_CONV_P5_LROW 64u
_Static_assert((EXEC_CONV_P5_LROW & (1u | 2u | 4u | 8u | 16u | EXEC_CONV_P5_LBLOCK)) == 0u, "param[5] LROW bit collides");
// The texture memory owner's conversions (xn_tm_game.c): leave the job out if none of its pages is mapped any more when it is encoded. It
// counts as done. The copy then keeps the bytes it has, instead of what an unmapped page reads as; the owner knows from the page edit
// that they are not current. One page is enough to keep a job, so whoever wants single pages left out sends them as jobs of their own.
#define EXEC_CONV_P5_LEAVE 128u
// How many of its guest bytes are on pages that are not mapped: all of them = leave it out.
static inline uint64_t execConvGone(const GpuConvertJob *j, uint32_t (*page_at)(void *, uint64_t), void *ctx) {
  if (!(j->param[5] & EXEC_CONV_P5_LEAVE) || !page_at || !j->bytes) return 0;
  const uint64_t end = j->va + j->bytes;
  uint64_t gone = 0;
  for (uint64_t va = j->va, next; va < end; va = next) {
    next = (va / MEM_PAGE + 1u) * MEM_PAGE;
    if (next > end) next = end;
    if (page_at(ctx, va) == MEM_NONE) gone += next - va;
  }
  return gone;
}
static inline int execUploadSparseRect(const GpuConvertJob *job, uint32_t block, uint32_t *px, uint32_t *py,
                                       uint32_t *pw, uint32_t *ph) {
  const uint32_t *p = job->param;
  if (!(p[5] & EXEC_CONV_P5_LBLOCK) || job->to_title || !block || !*pw || !*ph) return (p[5] & 1u) != 0;
  const uint32_t bw = (p[0] >> 13) & 31u, bh = (p[0] >> 18) & 15u;
  if (bw > 16u || bh > 15u) return (p[5] & 1u) != 0;
  const uint64_t lw = (uint64_t)block << bw, lh = (uint64_t)block << bh;
  const uint64_t y0 = *py / lh * lh;
  uint64_t x0 = *px / lw * lw, x1 = ((uint64_t)*px + *pw + lw - 1u) / lw * lw, y1 = ((uint64_t)*py + *ph + lh - 1u) / lh * lh;
  if (p[5] & EXEC_CONV_P5_LROW) {   // the whole block row (pitch layout blocks), as the uncropped job's
    const uint64_t rw = (uint64_t)p[1] * lw;
    if (rw > x1) x1 = rw;
    x0 = 0;
  }
  if (y1 > UINT32_MAX) y1 = UINT32_MAX;
  if (x1 > UINT32_MAX) x1 = UINT32_MAX;
  *px = (uint32_t)x0; *py = (uint32_t)y0; *pw = (uint32_t)(x1 - x0); *ph = (uint32_t)(y1 - y0);
  return 0;
}

// Sorted, merged VA spans and a handle set for upload scope evaluation. Only overlapping or abutting [lo, hi) intervals merge, never
// across gaps, so the byte union is the same. Scans under the lock become binary searches instead of nconv_vas * njobs comparisons.
typedef struct { uint64_t lo, hi; } ExecVaSpan;

static inline void execVaSpanSiftDown_(ExecVaSpan *a, uint32_t root, uint32_t n) {
  while (1) {
    uint32_t left = (root << 1) + 1u;
    if (left >= n) break;
    uint32_t best = left;
    if (left + 1u < n && (a[left + 1u].lo > a[left].lo ||
        (a[left + 1u].lo == a[left].lo && a[left + 1u].hi > a[left].hi))) best = left + 1u;
    if (a[root].lo > a[best].lo || (a[root].lo == a[best].lo && a[root].hi >= a[best].hi)) break;
    ExecVaSpan tmp = a[root]; a[root] = a[best]; a[best] = tmp;
    root = best;
  }
}

static inline uint32_t execVaSpansBuild(const GpuConvertJob *jobs, uint32_t n, ExecVaSpan *out) {
  uint32_t m = 0u;
  for (uint32_t k = 0; k < n; k++) {
    if (!jobs[k].va || !jobs[k].bytes) continue;
    const uint64_t va = jobs[k].va;
    const uint64_t end = (jobs[k].bytes > UINT64_MAX - va) ? UINT64_MAX : va + jobs[k].bytes;
    out[m++] = (ExecVaSpan){va, end};
  }
  if (m <= 1u) return m;
  if (m <= 16u) {
    for (uint32_t i = 1u; i < m; i++) {
      ExecVaSpan key = out[i];
      uint32_t j = i;
      while (j > 0u && (out[j - 1u].lo > key.lo ||
             (out[j - 1u].lo == key.lo && out[j - 1u].hi > key.hi))) {
        out[j] = out[j - 1u];
        j--;
      }
      out[j] = key;
    }
  } else {
    for (uint32_t i = m >> 1; i-- > 0u;) execVaSpanSiftDown_(out, i, m);
    for (uint32_t end = m; end > 1u;) {
      end--;
      ExecVaSpan tmp = out[0]; out[0] = out[end]; out[end] = tmp;
      execVaSpanSiftDown_(out, 0u, end);
    }
  }
  uint32_t w = 1u;
  for (uint32_t i = 1u; i < m; i++) {
    if (out[i].lo <= out[w - 1u].hi) {
      if (out[i].hi > out[w - 1u].hi) out[w - 1u].hi = out[i].hi;
    } else {
      out[w++] = out[i];
    }
  }
  return w;
}

static inline int execVaSpansOverlap(const ExecVaSpan *spans, uint32_t n, uint64_t va, uint64_t bytes) {
  if (!n || !bytes) return 0;
  const uint64_t end = (bytes > UINT64_MAX - va) ? UINT64_MAX : va + bytes;
  if (end <= spans[0].lo || va >= spans[n - 1u].hi) return 0;
  uint32_t lo = 0u, hi = n;
  while (lo < hi) {
    const uint32_t mid = lo + ((hi - lo) >> 1);
    if (spans[mid].hi <= va) lo = mid + 1u;
    else hi = mid;
  }
  return (lo < n && spans[lo].lo < end) ? 1 : 0;
}

static inline void execU32SiftDown_(uint32_t *a, uint32_t root, uint32_t n) {
  while (1) {
    uint32_t left = (root << 1) + 1u;
    if (left >= n) break;
    uint32_t best = left;
    if (left + 1u < n && a[left + 1u] > a[left]) best = left + 1u;
    if (a[root] >= a[best]) break;
    uint32_t tmp = a[root]; a[root] = a[best]; a[best] = tmp;
    root = best;
  }
}

static inline uint32_t execU32SortUnique(uint32_t *a, uint32_t n) {
  if (n <= 1u) return n;
  if (n <= 16u) {
    for (uint32_t i = 1u; i < n; i++) {
      uint32_t key = a[i], j = i;
      while (j > 0u && a[j - 1u] > key) { a[j] = a[j - 1u]; j--; }
      a[j] = key;
    }
  } else {
    for (uint32_t i = n >> 1; i-- > 0u;) execU32SiftDown_(a, i, n);
    for (uint32_t end = n; end > 1u;) {
      end--;
      uint32_t tmp = a[0]; a[0] = a[end]; a[end] = tmp;
      execU32SiftDown_(a, 0u, end);
    }
  }
  uint32_t u = 1u;
  for (uint32_t i = 1u; i < n; i++) if (a[i] != a[u - 1u]) a[u++] = a[i];
  return u;
}

typedef struct { uint32_t *slots; uint32_t mask; } ExecHandleSet;

static inline uint32_t execHandleSetCap(uint32_t max_entries) {
  uint32_t cap = 16u;
  const uint32_t need = max_entries * 2u + 1u;
  while (cap < need && cap < (1u << 20)) cap <<= 1;
  return cap;
}

static inline void execHandleSetInit(ExecHandleSet *s, uint32_t *buf, uint32_t cap) {
  memset(buf, 0, (size_t)cap * sizeof *buf);
  s->slots = buf;
  s->mask = cap - 1u;
}

static inline void execHandleSetAdd(ExecHandleSet *s, uint32_t h) {
  if (!h) return;
  uint32_t idx = (h * 2654435761u) & s->mask;
  while (s->slots[idx] && s->slots[idx] != h) idx = (idx + 1u) & s->mask;
  s->slots[idx] = h;
}

static inline int execHandleSetHas(const ExecHandleSet *s, uint32_t h) {
  if (!h) return 0;
  uint32_t idx = (h * 2654435761u) & s->mask;
  while (s->slots[idx]) {
    if (s->slots[idx] == h) return 1;
    idx = (idx + 1u) & s->mask;
  }
  return 0;
}
