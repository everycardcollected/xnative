// xn_tm_check.c: checks of the texture memory owner in a running game (xn_tm_check.h).
#include "xn_tm_check.h"

#include <stdio.h>
#include <stdlib.h>

static void add1(uint64_t *n) { __atomic_add_fetch(n, 1, __ATOMIC_RELAXED); }

// The owner as a claim source.
static uint32_t tm_handles(void *ctx, uint32_t after, uint32_t *out, uint32_t cap) {
  return xnTmHandles(((XnTmCheck *)ctx)->tm, after, out, cap);
}

static uint32_t tm_claims(void *ctx, uint32_t handle, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found) {
  XnTmCheck *c = ctx;
  // One call for all parts: the list may change between two calls, and then a part would be skipped or listed twice.
  XnTmClaim *cl = malloc((cap ? cap : 1) * sizeof *cl);
  const uint32_t n = cl ? xnTmClaims(c->tm, handle, first, cl, cap) : 0;
  const uint8_t fmt = n && c->format ? c->format(c->ctx, handle) : 0;
  for (uint32_t k = 0; k < n && k < cap; k++)
    out[k] = (XnHPart){.stor_va = cl[k].va, .lo = cl[k].lo, .hi = cl[k].hi, .seq = cl[k].ver, .page = cl[k].page,
                       .slot = cl[k].index, .part = (uint8_t)cl[k].part, .fmt = fmt};
  free(cl);
  if (found) *found = n > 0;
  return n;
}

static uint64_t tm_seq(void *ctx, uint32_t handle, uint32_t slot) {
  XnTmCheck *c = ctx;
  const uint64_t ver = xnTmClaimVer(c->tm, handle, slot);
  add1(&c->compared);
  if (!ver) add1(&c->gone);
  return ver;
}

static uint32_t tm_jobs(void *ctx, uint32_t handle, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  XnTmCheck *c = ctx;
  const uint32_t n = c->jobs(c->ctx, handle, lo, hi, out, max);
  add1(&c->asked);
  if (!n) add1(&c->no_jobs);
  if (n > max) add1(&c->cut_jobs);
  return n;
}

static void tm_describe(void *ctx, uint32_t handle, uint32_t page, char *buf, uint32_t cap) {
  XnTmCheck *c = ctx;
  if (c->describe) c->describe(c->ctx, handle, page, buf, cap);
  else snprintf(buf, cap, "texmem");
}

XnHClaims xnTmCheckClaims(XnTmCheck *c) {
  return (XnHClaims){.ctx = c, .handles = tm_handles, .claims = tm_claims, .seq_now = tm_seq, .jobs = tm_jobs, .describe = tm_describe};
}

void xnTmCheckReport(const XnTmCheck *c, const char *why) {
#define N(f) (unsigned long long)__atomic_load_n(&c->f, __ATOMIC_RELAXED)
  fprintf(stderr, "[TM_CHECK] %s asked=%llu no_jobs=%llu cut_jobs=%llu compared=%llu gone=%llu\n", why, N(asked), N(no_jobs),
          N(cut_jobs), N(compared), N(gone));
#undef N
}

// Two sources as one.
enum { JOIN_CAP = 64 };
// Marks the counters of `b`: a texture that changes its owner between probe and compare must not look unchanged because
// the two owners happen to count the same number.
static const uint64_t FROM_B = 1ull << 63;

// Both lists are ascending and start above `after`, so their union's first `cap` entries are the next ones: nothing is
// skipped, whichever side has more.
static uint32_t join_handles(void *ctx, uint32_t after, uint32_t *out, uint32_t cap) {
  const XnTmJoin *j = ctx;
  uint32_t ha[JOIN_CAP], hb[JOIN_CAP], ia = 0, ib = 0, n = 0;
  if (cap > JOIN_CAP) cap = JOIN_CAP;
  const uint32_t na = j->a.handles(j->a.ctx, after, ha, cap), nb = j->b.handles(j->b.ctx, after, hb, cap);
  while (n < cap && (ia < na || ib < nb)) {
    if (ib == nb || (ia < na && ha[ia] < hb[ib])) out[n++] = ha[ia++];
    else out[n++] = hb[ib++];
  }
  return n;
}

static uint32_t join_claims(void *ctx, uint32_t handle, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found) {
  const XnTmJoin *j = ctx;
  const uint32_t n = j->b.claims(j->b.ctx, handle, first, out, cap, found);
  if (!n) return j->a.claims(j->a.ctx, handle, first, out, cap, found);
  for (uint32_t k = 0; k < n && k < cap; k++) out[k].seq |= FROM_B;
  return n;
}

static uint64_t join_seq(void *ctx, uint32_t handle, uint32_t slot) {
  const XnTmJoin *j = ctx;
  // The old engine first: it does not know the new owner's handles, and the new owner counts what it is asked.
  const uint64_t a = j->a.seq_now(j->a.ctx, handle, slot);
  if (a) return a;
  const uint64_t b = j->b.seq_now(j->b.ctx, handle, slot);
  return b ? b | FROM_B : 0;
}

static int in_b(const XnTmJoin *j, uint32_t handle) {
  XnHPart p;
  int32_t found = 0;
  return j->b.claims(j->b.ctx, handle, 0, &p, 1, &found) > 0;
}

static uint32_t join_jobs(void *ctx, uint32_t handle, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  const XnTmJoin *j = ctx;
  const XnHClaims *s = in_b(j, handle) ? &j->b : &j->a;
  return s->jobs(s->ctx, handle, lo, hi, out, max);
}

static void join_describe(void *ctx, uint32_t handle, uint32_t page, char *buf, uint32_t cap) {
  const XnTmJoin *j = ctx;
  const XnHClaims *s = in_b(j, handle) ? &j->b : &j->a;
  if (s->describe) s->describe(s->ctx, handle, page, buf, cap);
}

// These two are about guest memory, not about a texture: the old engine's answer holds for both.
static uint32_t join_ds_hits(void *ctx, uint64_t va, uint64_t bytes) {
  const XnTmJoin *j = ctx;
  return j->a.ds_hits ? j->a.ds_hits(j->a.ctx, va, bytes) : 0;
}
static void join_inspect_mem(void *ctx, uint32_t page, uint8_t part, uint64_t va, char *buf, uint32_t cap) {
  const XnTmJoin *j = ctx;
  if (j->a.inspect_mem) j->a.inspect_mem(j->a.ctx, page, part, va, buf, cap);
}

XnHClaims xnTmCheckJoin(XnTmJoin *j) {
  return (XnHClaims){j, join_handles, join_claims, join_seq, join_jobs, join_describe, join_ds_hits, join_inspect_mem};
}

// The memory line.
uint32_t xnTmGateEvery(const char *on, const char *every) {
  if (!on || on[0] < '1' || on[0] > '3') return 0;
  const long n = every ? strtol(every, NULL, 10) : 0;
  return n > 0 && n < 1000000 ? (uint32_t)n : 30;
}

// Sizes are in MiB.
int xnTmGateFormat(char *buf, size_t cap, const XnTmGate *g, const XnTmStats *s) {
#define MIB(x) ((double)(x) / (1 << 20))
  return snprintf(buf, cap,
                  "[MEMGATE] f3d=%llu mtl=%.1f tex_live=%.1f tex_dead=%.1f tex_pool=%.1f title_used=%.1f released=%llu refilled=%.1f "
                  "conv=%.1f wasted=%.1f wait_ms=%.1f late=%llu bad_use=%llu",
                  (unsigned long long)g->f3d, MIB(g->mtl), MIB(s->live_bytes), MIB(s->dead_bytes), MIB(g->tex_pool), MIB(g->title_used),
                  (unsigned long long)s->releases, MIB(s->refilled), MIB(s->converted), MIB(s->wasted), g->wait_ms,
                  (unsigned long long)s->late, (unsigned long long)s->bad_use);
#undef MIB
}

// The levels of large textures.
void xnTmLevelsAdd(XnTmLevelsLine *l, const XnTmLevels *f, double ms) {
  XnTmLevels s = *f;
  s.finer += l->now.finer; s.coarser += l->now.coarser; s.kept_bytes += l->now.kept_bytes; s.kept_pieces += l->now.kept_pieces;
  s.came_bytes += l->now.came_bytes; s.begun += l->now.begun; s.begun_bytes += l->now.begun_bytes; s.ended += l->now.ended; s.looked += l->now.looked;
  l->now = s;
  l->ms += ms;
  if (ms > l->max_ms) l->max_ms = ms;
  if (l->n == XN_TM_LEVEL_FRAMES) { l->left_out++; return; }
  l->changes[l->n] = (uint32_t)(f->finer + f->coarser);
  l->kept_kib[l->n] = (uint32_t)(f->kept_bytes >> 10);
  l->pieces[l->n++] = (uint32_t)f->kept_pieces;
}

// MiB, but the per frame list of kept bytes, which is in KiB.
int xnTmLevelsFormat(char *buf, size_t cap, uint64_t f3d, XnTmLevelsLine *l) {
#define MIB(x) ((double)(x) / (1 << 20))
#define U(x) (unsigned long long)(x)
  const XnTmLevels *s = &l->now;
  int n = snprintf(buf, cap,
                   "[TM_LEVELS] f3d=%llu paged=%.1f named=%.1f whole=%.1f textures=%llu above=%llu empty=%llu/%.1f "
                   "partly=%llu mixed=%llu/%.1f finer=%llu coarser=%llu kept=%.2f pieces=%llu came=%.1f begun=%llu/%.1f ended=%llu looked=%llu "
                   "ms=%.2f max_ms=%.3f left_out=%u",
                   U(f3d), MIB(s->paged), MIB(s->named), MIB(s->whole), U(s->textures), U(s->above),
                   U(s->empty_textures), MIB(s->empty), U(s->partly), U(s->mixed), MIB(s->mixed_bytes), U(s->finer), U(s->coarser),
                   MIB(s->kept_bytes), U(s->kept_pieces), MIB(s->came_bytes), U(s->begun), MIB(s->begun_bytes), U(s->ended), U(s->looked),
                   l->ms, l->max_ms, l->left_out);
#undef U
#undef MIB
  const struct { const char *name; const uint32_t *v; } per[3] = {{"changes", l->changes}, {"kept_kib", l->kept_kib}, {"pieces", l->pieces}};
  for (int k = 0; k < 3; k++)
    for (uint32_t i = 0; i < l->n && n >= 0 && (size_t)n < cap; i++)
      n += i ? snprintf(buf + n, cap - (size_t)n, ",%u", per[k].v[i]) : snprintf(buf + n, cap - (size_t)n, " frame_%s=%u", per[k].name, per[k].v[i]);
  *l = (XnTmLevelsLine){0};
  return n;
}
