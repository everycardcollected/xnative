// Part of exec_metal.m (encoding thread). `set BOOM_SKIP N`: 1 leaves out a particle job over mesh triangles when none of them can touch
// a sphere of its emitter; 2 leaves nothing out and checks; 3 checks with spheres of half their size, which has to be found. Such a job
// writes nothing: EmitCounts adds 0 to its emitter's counter, the four Emit shaders leave before their first write.
// The boxes come from a helper thread (xn_boom_box.h). A box is used once the piece's buffers had the same bytes twice, TRUST_NS apart,
// and only while the piece stays in use: after a gap of GAP_NS, and every AGAIN_NS, the bytes are compared anew. Everything a frame
// changes (record, bones, spheres) is read at hand-over, and only if no GPU write to it is still open. Whatever is not known, not
// readable or over the time limit runs.
// For every job: an emitter with a wild number of shapes makes no new particles (btFirst). Neither the time limit nor a missing twin or
// mesh record goes past that.
// Check: a counting job of an emitter whose jobs are all found empty has to leave the emitter's counter at 0. It is read when the GPU has
// ended the ticket.
#include "xn_boom_box.h"
#include "xn_boom_twin.h"
uint32_t g_xn_boom_skip = 1u;   // on by default. XNATIVE_BOOM_SKIP=0 or BOOM_SKIP 0 in a control script: every job runs
__attribute__((constructor)) static void boom_skip_env(void) { const char *v = getenv("XNATIVE_BOOM_SKIP"); if (v && *v >= '0' && *v <= '3') g_xn_boom_skip = (uint32_t)(*v - '0'); }
// `set BOOM_DICE 1` (XNATIVE_BOOM_DICE, on by default), for the rows of BOOM_LIST: thread groups in reach that the shaders' random
// rounding leaves without a particle are left out too (bb_runs_dice).
uint32_t g_xn_boom_dice = 1u;
enum { BOOM_MS = 20 };   // ms a frame the test may take; after that jobs run whole. A small limit costs more GPU time in full explosions
                         // than the test does
__attribute__((constructor)) static void boom_dice_env(void) { const char *v = getenv("XNATIVE_BOOM_DICE"); if (v && (*v == '0' || *v == '1')) g_xn_boom_dice = (uint32_t)(*v - '0'); }
uint32_t g_xn_boom_thin;   // `set BOOM_THIN N`, changes the picture, off: N of 8 thread groups that may make a particle are left out,
                           // another N in every frame, so fires and smoke over meshes have fewer particles. Count and emission must leave
                           // out the same ones
static uint32_t boom_thin(uint16_t *g, uint32_t n, uint32_t word, uint32_t out) {
  uint32_t m = 0;
  for (uint32_t i = 0; i < n; i++) { uint32_t h = (g[i] + 1u) * 2654435761u ^ word * 2246822519u; h ^= h >> 15; h *= 3266489917u; if ((h >> 29) >= out) g[m++] = g[i]; }
  return m;
}
static struct { uint64_t near, left, untold; } g_dice;   // groups in reach, those left, jobs whose triangles or time weren't there
static uint8_t boom_kind(uint64_t guest) {
  switch ((uint32_t)(guest >> 32)) { case 0xf378d3d0u: return 1u; case 0x103c8dd0u: case 0x95fb86e5u: case 0xd7244eb2u: case 0xafb969c4u: return 2u; default: return 0u; }
}
enum { BS_EMS = 1024, BS_SLOTS = 8192, BS_WAIT = 64, BS_EMIT = 1024, BS_LATE = 8, BS_TABS = 4, BS_RUNS = 1 << 17, BS_HIST = 64 };
static const uint64_t BS_TRUST_NS = 200000000ull, BS_GAP_NS = 150000000ull, BS_AGAIN_NS = 3000000000ull;
typedef struct { uint64_t ib, vb, ibn, vbn; uint32_t r2, r3, r6, r7, n, fl, sk, pad; } BsKey;
typedef struct {
  BsKey k; uint32_t used;
  _Atomic uint32_t state;       // 0 new, 1 with the helper, 2 has boxes, 3 not to be had
  uint64_t clean;               // the ticket in which no open GPU write to its buffers was found, encoding thread only
  uint64_t hash, since, checked, last, seen_gpu; uint8_t off;   // since: when these bytes were first seen; last: last use, encoding thread only
  uint64_t clean_gen, bytes;   // clean_gen: the tracker's count of GPU writes at that look; bytes: what p takes, counted in g_bs_bytes
  uint32_t changes; BbPiece p;
} BsSlot;
typedef struct { uint64_t ticket, gen, ev, sv; uint32_t second, ns, ef, mode, word; float dens; uint8_t rows[16 * 40];
  uint64_t bticket, bgen, bev; int known; } BsEm;   // an emitter, once a ticket. The second line: when and where ns and second were read, for the bound; known 0: they couldn't be
static struct {
  BsEm *em; BtTwin *tw; uint64_t twins, lone, wild, blind;   // wild: jobs left out for their emitter's counts; blind: jobs whose emitter's counts, or the table that names it, couldn't be read, so they were not bounded; lone: emitting jobs whose counting job isn't known: they run whole
  uint16_t *run; uint32_t nrun; uint64_t run_ticket;   // BOOM_LIST: the groups in reach, of this ticket's jobs
  BsSlot **s; dispatch_queue_t q; _Atomic uint32_t waiting; uint32_t filled;   // s: open addressing; the pieces themselves stay where they are
  uint64_t swept, back, full;   // last look for unused pieces; given back; not made because the memory was full
  uint64_t stale, t_print, ns, jobs, groups, out, out_groups, nobox, young, gpu, unread, late, ns_frame, frame_at, worst;
  struct { uint64_t ticket, va; uint32_t mode; uint8_t seen[BS_EMIT], touch[BS_EMIT]; uint32_t on; } chk[BS_LATE];
  uint64_t chk_ok, chk_zero, chk_bad, chk_lost, chk_over, chk_clean;   // over: a later ticket with the same counter was already handed over when it was read, so its number can be the later one's; clean: right zeros without such a ticket
  struct { uint64_t ticket, va; uint8_t touch[BS_EMIT]; } hist[BS_HIST]; uint32_t nhist;   // the last tickets with counting jobs, for the check: does an emitter's counter span two of them?
  uint32_t mode_was; uint64_t turned;   // the ticket in which the mode changed: its earlier jobs were never noted, so its emitters can't be judged
  struct { uint64_t va; uint32_t t[0x140 / 4]; } tab[BS_TABS]; uint64_t tab_ticket, tab_gen; uint32_t ntab;
} g_bs;
// The memory of all pieces: from BS_ROOM on those not used for 3 s go, below it those not used for a minute; none are made at twice that.
static _Atomic uint64_t g_bs_bytes; static const uint64_t g_bs_room = 256ull << 20;
static uint64_t bs_piece_bytes(const BbPiece *p) {
  return (p->b ? ((uint64_t)p->nc + p->nf) * sizeof *p->b + (p->nr + 1ull) * sizeof *p->run : 0ull) + (p->t ? sizeof *p->t + ((p->t->n + 63ull) & ~63ull) * 47ull : 0ull);
}
static void bs_drop(BsSlot *s) { atomic_fetch_sub_explicit(&g_bs_bytes, s->bytes, memory_order_relaxed); s->bytes = 0u; bb_free(&s->p); }   // helper thread
static uint64_t bs_hash(uint64_t h, const uint8_t *p, uint64_t n) {
  for (; n >= 8u; p += 8, n -= 8u) { uint64_t w; memcpy(&w, p, 8); h = (h ^ w) * 0x9e3779b97f4a7c15ull; h ^= h >> 29; }
  for (; n; p++, n--) h = (h ^ *p) * 0x100000001b3ull;
  return h;
}
static void bs_make(Mem *m, BsSlot *s) {   // helper thread
  static uint8_t *ib, *vb; static uint64_t ibc, vbc;   // one serial queue
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (s->k.ibn > ibc) { ib = reallocf(ib, s->k.ibn); ibc = ib ? s->k.ibn : 0u; }
  if (s->k.vbn > vbc) { vb = reallocf(vb, s->k.vbn); vbc = vb ? s->k.vbn : 0u; }
  uint32_t to = 3u;
  if (ib && vb && ml_read(m, s->k.ib, ib, s->k.ibn) && ml_read(m, s->k.vb, vb, s->k.vbn)) {
    const uint64_t h = bs_hash(bs_hash(0x51ull, ib, s->k.ibn), vb, s->k.vbn);
    if (s->p.b && h == s->hash) to = 2u;
    else {
      uint32_t r[41] = {0}; r[2] = s->k.r2; r[3] = s->k.r3; r[6] = s->k.r6; r[7] = s->k.r7; r[12] = s->k.n; r[16] = s->k.fl;
      if (s->p.b) { bs_drop(s); s->changes++; }
      s->hash = h; s->since = now;
      if (s->changes < 4u && bb_build(ib, s->k.ibn, vb, s->k.vbn, r, (int)s->k.sk, 1, &s->p)) { to = 2u; s->bytes = bs_piece_bytes(&s->p); atomic_fetch_add_explicit(&g_bs_bytes, s->bytes, memory_order_relaxed); }   // bytes that keep changing: given up
    }
  }
  if (ibc > 8u << 20) { free(ib); ib = NULL; ibc = 0u; }   // a rare large one doesn't stay
  if (vbc > 8u << 20) { free(vb); vb = NULL; vbc = 0u; }
  s->checked = now;
  atomic_store_explicit(&s->state, to, memory_order_release);
  atomic_fetch_sub_explicit(&g_bs.waiting, 1u, memory_order_relaxed);
}
static uint32_t bs_place(const BsKey *k) { return (uint32_t)(bs_hash(7u, (const uint8_t *)k, sizeof *k) >> 40) & (BS_SLOTS - 1u); }
static BsSlot *bs_slot(const BsKey *k) {
  uint32_t i = bs_place(k);
  for (uint32_t n = 0; n < BS_SLOTS; n++, i = (i + 1u) & (BS_SLOTS - 1u)) {
    BsSlot *s = g_bs.s[i];
    if (!s) {
      if (g_bs.filled >= BS_SLOTS * 3u / 4u || !(s = calloc(1, sizeof *s))) return NULL;
      s->k = *k; g_bs.s[i] = s; g_bs.filled++; return s;
    }
    if (!memcmp(&s->k, k, sizeof *k)) return s;
  }
  return NULL;
}
// Every 2 s, encoding thread: pieces nobody asked for go back. The title streams its world, so their addresses never come again. The helper frees them; it runs one thing at a time, and none of these is with it.
static void bs_sweep(uint64_t now) {
  if (now - g_bs.swept < 2000000000ull) return;
  g_bs.swept = now;
  const uint64_t age = atomic_load_explicit(&g_bs_bytes, memory_order_relaxed) > g_bs_room || g_bs.filled > BS_SLOTS / 2u ? 3000000000ull : 60000000000ull;
  uint32_t n = 0, live = 0;
  for (uint32_t i = 0; i < BS_SLOTS; i++) { const BsSlot *s = g_bs.s[i]; n += s && now - s->last > age && !s->seen_gpu && atomic_load_explicit(&s->state, memory_order_acquire) != 1u; }
  if (!n) return;
  BsSlot **gone = malloc(n * sizeof *gone), **t = calloc(BS_SLOTS, sizeof *t);
  if (!gone || !t) { free(gone); free(t); return; }
  uint32_t m = 0;
  for (uint32_t i = 0; i < BS_SLOTS; i++) {
    BsSlot *const s = g_bs.s[i];
    if (!s) continue;
    if (m < n && now - s->last > age && !s->seen_gpu && atomic_load_explicit(&s->state, memory_order_acquire) != 1u) { gone[m++] = s; continue; }
    uint32_t at = bs_place(&s->k);
    while (t[at]) at = (at + 1u) & (BS_SLOTS - 1u);
    t[at] = s; live++;
  }
  free(g_bs.s); g_bs.s = t; g_bs.filled = live; g_bs.back += m;
  dispatch_async(g_bs.q, ^{ for (uint32_t i = 0; i < m; i++) { bs_drop(gone[i]); free(gone[i]); } free(gone); });
}
static void bs_ask(ExecMetal *d, BsSlot *s) {
  if (atomic_load_explicit(&g_bs.waiting, memory_order_relaxed) >= BS_WAIT) return;
  if (!s->bytes && atomic_load_explicit(&g_bs_bytes, memory_order_relaxed) > 2u * g_bs_room) { g_bs.full++; return; }
  atomic_fetch_add_explicit(&g_bs.waiting, 1u, memory_order_relaxed);
  atomic_store_explicit(&s->state, 1u, memory_order_relaxed);
  Mem *m = d->mem;
  dispatch_async(g_bs.q, ^{ bs_make(m, s); });
}
// For the check: does the GPU read the same bytes at these addresses as the processor? A copy by the GPU, every 300 tickets a slot,
// compared once its ticket has ended.
enum { BS_GQ = 48 };
static struct { uint64_t ticket; BsSlot *s; uint8_t *cpu; void *mtl; uint64_t n; } g_gq[BS_GQ];
static struct { uint64_t jobs, meshes, empty, lost, more; } g_off;
static uint64_t g_gq_ok, g_gq_bad, g_gq_none;
static void bs_gpu_bytes(__unsafe_unretained ExecMetal *d, BsSlot *s, const uint8_t *cpu) {
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull, n = s->k.ibn + s->k.vbn;
  uint32_t at = BS_GQ;
  for (uint32_t i = 0; i < BS_GQ; i++) {
    if (g_gq[i].s && g_gq[i].ticket <= ended) {
      id<MTLBuffer> b = (__bridge_transfer id<MTLBuffer>)g_gq[i].mtl;
      const uint8_t *g = b.contents, *c = g_gq[i].cpu; const uint64_t m = g_gq[i].n, ibn = g_gq[i].s->k.ibn;
      uint64_t bad = 0, first = 0, last = 0;
      for (uint64_t k = 0; k + 4u <= m; k += 4u) if (memcmp(g + k, c + k, 4)) { if (!bad++) first = k; last = k; }
      if (!bad) g_gq_ok++;
      else if (g_gq_bad++ < 60u) { uint32_t x[8]; memcpy(x, c + first, 16); memcpy(x + 4, g + first, 16);
        fprintf(stderr, "[BOOM_LIST] GPU reads other bytes: %u triangles, ib %llx + %llx, vb %llx + %llx, %llu words from %s%llx to %llx; processor %08x %08x %08x %08x, GPU %08x %08x %08x %08x\n", g_gq[i].s->k.n, (unsigned long long)g_gq[i].s->k.ib, (unsigned long long)ibn,
          (unsigned long long)g_gq[i].s->k.vb, (unsigned long long)(m - ibn), (unsigned long long)bad, first < ibn ? "ib " : "vb ", (unsigned long long)(first < ibn ? first : first - ibn), (unsigned long long)(last < ibn ? last : last - ibn), x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]); }
      free(g_gq[i].cpu); memset(&g_gq[i], 0, sizeof g_gq[i]);
    }
    if (!g_gq[i].s) at = i;
  }
  if (at == BS_GQ || (s->seen_gpu && s->seen_gpu + 300u > d->f->ticket)) return;
  uint64_t oi = 0, ov = 0;
  id<MTLBuffer> bi = buffer(d, s->k.ib, s->k.ibn, &oi), bv = buffer(d, s->k.vb, s->k.vbn, &ov), to = nil;
  if (!bi || !bv || (oi | ov | s->k.ibn | s->k.vbn) & 3u) { s->seen_gpu = d->f->ticket; g_gq_none++; return; }
  uint8_t *c = malloc(n);
  if (!c || !(to = [d->device newBufferWithLength:n options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked])) { free(c); return; }
  resident(d, to, XN_LEDGER_EXEC_MISC);
  memcpy(c, cpu, n);
  id<MTL4ComputeCommandEncoder> e = need_stage(d, MTLStageBlit);
  if (!e) { free(c); return; }
  const MTLStages all = MTLStageDispatch | MTLStageBlit;
  [e barrierAfterQueueStages:all beforeStages:all visibilityOptions:VIS];
  [e barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:VIS];
  [e copyFromBuffer:bi sourceOffset:oi toBuffer:to destinationOffset:0 size:s->k.ibn];
  [e copyFromBuffer:bv sourceOffset:ov toBuffer:to destinationOffset:s->k.ibn size:s->k.vbn];
  [e barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:VIS];
  s->seen_gpu = d->f->ticket;
  g_gq[at].ticket = d->f->ticket; g_gq[at].s = s; g_gq[at].cpu = c; g_gq[at].mtl = (__bridge_retained void *)to; g_gq[at].n = n;
}
#include "exec_boom_miss.inc"
// `set BOOM_LIST 7`, a check: do the buffers still hold the bytes the boxes were made from? Slow. Encoding thread
static int bs_stale(__unsafe_unretained ExecMetal *d, BsSlot *s, uint64_t now) {
  static uint8_t *b; static uint64_t c;
  const uint64_t n = s->k.ibn + s->k.vbn;
  if (n > c) { b = reallocf(b, n); c = b ? n : 0u; if (!b) return 0; }
  if (!ml_read(d->mem, s->k.ib, b, s->k.ibn) || !ml_read(d->mem, s->k.vb, b + s->k.ibn, s->k.vbn)) return 0;
  bs_gpu_bytes(d, s, b);
  if (bs_hash(bs_hash(0x51ull, b, s->k.ibn), b + s->k.ibn, s->k.vbn) == s->hash) return 0;
  if (g_bs.stale++ < 24u) fprintf(stderr, "[BOOM_LIST] boxes out of date: ticket %llu, %u triangles, vertices at %llx, checked %.0f ms ago, changes %u\n", (unsigned long long)d->f->ticket, s->k.n, (unsigned long long)s->k.vb, (double)(now - s->checked) / 1e6, s->changes);
  bs_ask(d, s);
  return 1;
}
// 1: no triangle of this job can touch a sphere. em: the emitter's number
// late: over the time limit, only the bound on the emitter's counts
// run, near (BOOM_LIST, else NULL): the thread groups that may touch one; near -1: all of them
static int bs_look(__unsafe_unretained ExecMetal *d, const ExecStream *st, const ExecDispatch *x, const ExecBind *b, int counts, int late, uint64_t now, uint32_t *em, uint64_t *cnt, const uint16_t **run, int *near) {
  Mem *m = d->mem;
  const uint64_t vh = b->view_heap, sm = b->sampler_heap, ended = d->e ? execEnded(d->e) : 0ull;
  uint32_t j[16];
  *em = UINT32_MAX;
  if (!st->upload || b->compute.user_at + sizeof j > st->upload_bytes) return 0;
  memcpy(j, (const uint8_t *)st->upload + b->compute.user_at, sizeof j);
#define BS_OK(va, n) (!execNbRangeDirty(&d->nbDirty, ended, (va), (n)) || (g_bs.gpu++, 0))
#define BS_GET(va, out, n) ((BS_OK(va, n) && (ml_read(m, (va), (out), (n)) || (g_bs.unread++, 0))))
  const uint64_t tv = execNbDescVa(vh, sm, j[5], 0u);
  const uint64_t gen = d->nbDirty.gen;   // what was read earlier in this ticket counts until the GPU gets another write to do
  if (g_bs.tab_ticket != d->f->ticket || g_bs.tab_gen != gen) { g_bs.tab_ticket = d->f->ticket; g_bs.tab_gen = gen; g_bs.ntab = 0u; }
  uint32_t *t = NULL;
  for (uint32_t i = 0; i < g_bs.ntab && i < BS_TABS; i++) if (g_bs.tab[i].va == tv) t = g_bs.tab[i].t;
  if (!t) {
    const uint32_t i = g_bs.ntab % BS_TABS;
    g_bs.tab[i].va = 0u;
    if (!BS_GET(tv, g_bs.tab[i].t, sizeof g_bs.tab[i].t)) { g_bs.blind++; return 0; }
    g_bs.tab[i].va = tv; g_bs.ntab = g_bs.ntab < BS_TABS ? g_bs.ntab + 1u : BS_TABS + (g_bs.ntab + 1u) % BS_TABS; t = g_bs.tab[i].t;
  }
#define BS_V(at) (t + (at) / 4u)
#define BS_STRIDE(at) (t[(at) / 4u + 1u] >> 16 & 0x3fffu)
  const uint32_t at_s = counts ? 0u : 0x20u, at_m = counts ? 0x20u : 0x60u, at_e = counts ? 0x60u : 0x120u;
  if (BS_STRIDE(at_e) != 0x58cu) return 0;
  const int usual = BS_STRIDE(at_s) == 40u && BS_STRIDE(at_m) == 0xa4u;   // the bound needs the emitter alone
  if (usual) { *em = j[6]; *cnt = execNbCbGuestVa(BS_V(0x80), vh, sm); }
  if (usual && near && !counts) { uint32_t v[4]; *cnt = BS_GET(tv + 0x1c0u, v, sizeof v) ? execNbCbGuestVa(v, vh, sm) : 0ull; }   // the counter an emitting job adds to, for the check
  const uint64_t ev = execNbCbGuestVa(BS_V(at_e), vh, sm) + (uint64_t)j[6] * 0x58cu, rv = execNbCbGuestVa(BS_V(at_m), vh, sm) + (uint64_t)j[7] * 0xa4u;
  const uint64_t sv = execNbCbGuestVa(BS_V(at_s), vh, sm) + (uint64_t)j[6] * 640u;
  const BtKey bt = {.ev = ev, .sv = sv, .rec = j[7], .n = x->count[0], .j4 = j[4], .j8 = j[8]};
  g_bm_now.in[0] = 0u;
  BsEm *e = &g_bs.em[j[6] & (BS_EMS - 1u)];
  if (!e->known || e->bticket != d->f->ticket || e->bgen != gen || e->bev != ev) {   // two words, once for all jobs of an emitter until the GPU gets another write to do. Not known: asked again, the open write may have ended
    e->known = BS_GET(ev + 0x220u, &e->ns, 4u) && BS_GET(ev + 0x4e4u, &e->second, 4u);
    e->bticket = d->f->ticket; e->bgen = gen; e->bev = ev;
    static uint32_t told;
    if (e->known && btWild(e->ns, e->second) && told++ < 40u) fprintf(stderr, "[BOOM_SKIP] emitter %u at %llx has %u shapes, second count %u: ticket %llu f3d=%llu; its new particles are left out\n", j[6], (unsigned long long)ev, e->ns, e->second, (unsigned long long)d->f->ticket, (unsigned long long)xnProf3dFrame());
  }
  if (!e->known) g_bs.blind++;
  const int first = btFirst(late, e->known, e->ns, e->second);
  if (first == BT_OUT) {
    g_bs.wild++;
    if (counts) { BtTwin *const w = btCount(g_bs.tw, d->f->ticket, &bt); w->wild = w->empty = 1; }
    return 1;
  }
  if (!usual || x->count[1] != 1u || x->count[2] != 1u) return 0;   // one piece a job is all the rest knows
  if (!counts) {   // never decides for itself: its counting job's answer or whole, xn_boom_twin.h
    const BtTwin *a = btFind(g_bs.tw, d->f->ticket, &bt); uint32_t own[41];
    if (!a) { g_bs.lone++; return 0; }
    if (a->wild) { g_bs.twins++; return 1; }   // its emitter can't be read any more
    if (btWhole(a)) { g_bs.twins++; return 0; }
    if (!BS_GET(rv, own, sizeof own) || !btSameRecord(a, own)) { g_bs.lone++; return 0; }
    g_bs.twins++;
    if (run && !a->empty && a->near >= 0) { *run = g_bs.run + a->at; *near = a->near; }
    return a->empty;
  }
  BtTwin *const tw = btCount(g_bs.tw, d->f->ticket, &bt);   // whole, unless it gets to its end
  uint32_t r[41];
  if (first == BT_WHOLE || !e->known || !BS_GET(rv, r, sizeof r)) return 0;
  memcpy(tw->r, r, sizeof r);
  const uint32_t mode = __atomic_load_n(&g_xn_boom_skip, __ATOMIC_RELAXED);
  const uint32_t dice = __atomic_load_n(&g_xn_boom_dice, __ATOMIC_RELAXED);
  if (e->ticket != d->f->ticket || e->gen != gen || e->ev != ev || e->sv != sv || e->mode != mode) {
    e->ticket = 0u;
    if (!BS_GET(ev + 12u, &e->ef, 4u) || !BS_GET(ev + 0x234u, &e->dens, 4u) || !BS_GET(ev + 0x260u, &e->word, 4u)) return 0;
    if (!e->ns || !BS_GET(sv, e->rows, e->ns * 40u)) return 0;
    if (mode == 3u) for (uint32_t i = 0; i < e->ns; i++) { float q; memcpy(&q, e->rows + 40u * i + 12u, 4); q *= 0.5f; memcpy(e->rows + 40u * i + 12u, &q, 4); }
    e->ticket = d->f->ticket; e->gen = gen; e->ev = ev; e->sv = sv; e->mode = mode;
  }
  const uint32_t ns = e->ns, ef = e->ef; const uint8_t *rows = e->rows;
  const uint32_t sk = r[13] != UINT32_MAX && !(ef & 16u);
  uint32_t v[2][4];
  const uint64_t bind = execNbDescVa(vh, sm, j[8], 0u), tab2 = execNbDescVa(vh, sm, j[4], 0u);
  if (r[0] > 1000000u || r[1] > 1000000u || !BS_GET(bind + (uint64_t)r[0] * 32u, v[0], 16u) || !BS_GET(bind + (uint64_t)r[1] * 32u, v[1], 16u)) return 0;
  const BsKey k = {execNbCbGuestVa(v[0], vh, sm), execNbCbGuestVa(v[1], vh, sm), execNbCbBytes(v[0]), execNbCbBytes(v[1]), r[2], r[3], sk ? r[6] : 0u, sk ? r[7] : 0u, r[12], r[16], sk, 0u};
  if (!k.ibn || !k.vbn || k.ibn > (64u << 20) || k.vbn > (64u << 20)) return 0;
  BsSlot *s = bs_slot(&k);
  if (!s) { g_bs.nobox++; return 0; }
  const uint64_t gap = now - s->last;
  s->last = now;
  const uint32_t state = atomic_load_explicit(&s->state, memory_order_acquire);
  if (state == 0u) { bs_ask(d, s); g_bs.young++; return 0; }
  if (state == 1u) { g_bs.young++; return 0; }
  if (state == 3u) { if (now - s->checked > BS_AGAIN_NS && s->changes < 4u) bs_ask(d, s); g_bs.nobox++; return 0; }
  if (gap > BS_GAP_NS || s->checked < s->since + BS_TRUST_NS) {   // the same bytes a second time, or once more after a gap
    if (gap > BS_GAP_NS || now >= s->since + BS_TRUST_NS) bs_ask(d, s);
    g_bs.young++; return 0;
  }
  if (now - s->checked > BS_AGAIN_NS) { bs_ask(d, s); g_bs.young++; return 0; }
  if (s->clean != d->f->ticket || s->clean_gen != gen) { if (!BS_OK(k.vb, k.vbn) || !BS_OK(k.ib, k.ibn)) return 0; if (__atomic_load_n(&g_xn_boom_list, __ATOMIC_RELAXED) == 7u && bs_stale(d, s, now)) return 0; s->clean = d->f->ticket; s->clean_gen = gen; }
  float bones[BB_BONES * 12], was[BB_BONES * 12];
  uint64_t bone_at = 0u, map_at = 0u;
  int off = 0; const int looks = __atomic_load_n(&g_xn_boom_list, __ATOMIC_RELAXED) >= 2u;
  if (sk) {
    uint32_t vb[4]; uint8_t map[1024]; const int mapped = r[14] != UINT32_MAX;
    if (!BS_GET(tab2 + 0xa0u, vb, sizeof vb)) return 0;
    const uint64_t at = execNbCbGuestVa(vb, vh, sm) + (uint64_t)r[13] * 48u;
    bone_at = at;
    if (mapped && (!BS_GET(tab2 + 0xac0u, vb, sizeof vb) || !BS_GET(map_at = execNbCbGuestVa(vb, vh, sm) + r[14], map, sizeof map))) return 0;
    for (uint32_t i = 0; i < s->p.nb; i++) if (!BS_GET(at + 48ull * bb_bone(s->p.raw[i], r, mapped ? map : NULL), bones + 12u * i, 48u)) return 0;
    if (mapped && looks) {   // checks only: how often does the map leave a bone out, and what would the boxes say if such a corner kept
                             // its number?
      memcpy(was, bones, s->p.nb * 48u);
      for (uint32_t i = 0; i < s->p.nb; i++) {
        const uint32_t n = s->p.raw[i] + r[15];
        if (bb_u32(map + ((n >> 2) & 0x3fcu)) >> (n & 15u) & 1u) continue;
        off = 1;
        if (!BS_GET(at + 48ull * (n & 0xfffu), was + 12u * i, 48u)) { off = 0; break; }
      }
      if (off) { g_off.jobs++; if (!s->off) { s->off = 1u; g_off.meshes++; } }
    }
  }
  if (bm_on()) {
    g_bm_now = (BmJob){.ib = k.ib, .vb = k.vb, .ibn = (uint32_t)k.ibn, .vbn = (uint32_t)k.vbn};
    g_bm_now.in[0] = bm_in(d, 0u, rv, sizeof r); g_bm_now.in[1] = bm_in(d, 1u, sv, ns * 40u); g_bm_now.in[2] = bm_in(d, 2u, ev, 0x58cu);
    if (sk) { g_bm_now.in[3] = bm_in(d, 3u, bone_at, 512u * 48u); if (r[14] != UINT32_MAX) g_bm_now.in[4] = bm_in(d, 4u, map_at, 1024u); }
  }
  int empty, got = -1; uint32_t at = 0, reach = 1u;
  if (run) {
    if (g_bs.run_ticket != d->f->ticket) { g_bs.run_ticket = d->f->ticket; g_bs.nrun = 0u; }
    at = g_bs.nrun;
    if (g_bs.run && at + s->p.nr <= BS_RUNS) {
      uint32_t in = 0; const int told = dice && s->p.t && (looks || g_bs.ns_frame < BOOM_MS * 750000ull);
      if (told) { got = bb_runs_dice(&s->p, r, bones, rows, ns, x->count[0], e->dens, e->word, g_bs.run + at, &in); if (got >= 0) { g_dice.near += in; g_dice.left += (uint32_t)got; } }
      else { got = bb_runs(&s->p, r, bones, rows, ns, x->count[0], g_bs.run + at); in = got != 0; g_dice.untold += dice != 0u; }
      reach = in;
      const uint32_t thin = __atomic_load_n(&g_xn_boom_thin, __ATOMIC_RELAXED);
      if (thin && got > 0) got = (int)boom_thin(g_bs.run + at, (uint32_t)got, e->word, thin);
    }
    empty = !reach;   // out of reach, not only without a particle: BOOM_SKIP shares this answer
    if (got >= 0 && !empty) { g_bs.nrun += (uint32_t)got; *run = g_bs.run + at; *near = got; }
  } else empty = !bb_touch(&s->p, r, bones, rows, ns, 1);
  if (off) { const int o = !bb_touch(&s->p, r, was, rows, ns, 1); g_off.empty += (uint32_t)empty; g_off.lost += o && !empty; g_off.more += empty && !o; }
  tw->empty = empty; tw->near = got; tw->at = at;
  return empty;
#undef BS_V
#undef BS_STRIDE
#undef BS_GET
#undef BS_OK
}
static void bs_check(__unsafe_unretained ExecMetal *d, uint32_t em, uint64_t cnt, int empty) {   // counting jobs only
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull, ticket = d->f->ticket;
  uint32_t at = BS_LATE, h = (g_bs.nhist + BS_HIST - 1u) % BS_HIST;
  if (g_bs.hist[h].ticket != ticket || g_bs.hist[h].va != cnt) { h = g_bs.nhist; g_bs.nhist = (g_bs.nhist + 1u) % BS_HIST; memset(&g_bs.hist[h], 0, sizeof g_bs.hist[h]); g_bs.hist[h].ticket = ticket; g_bs.hist[h].va = cnt; }
  if (em < BS_EMIT && !empty) g_bs.hist[h].touch[em] = 1u;
  for (uint32_t i = 0; i < BS_LATE; i++) {
    if (g_bs.chk[i].on && (g_bs.chk[i].mode != g_xn_boom_skip || g_bs.chk[i].ticket <= g_bs.turned)) { g_bs.chk[i].on = 0u; g_bs.chk_lost++; }   // from a stretch with another mode: read too late
    if (g_bs.chk[i].on && g_bs.chk[i].ticket != ticket && g_bs.chk[i].ticket <= ended) {
      uint32_t c[BS_EMIT]; uint64_t later = 0u;   // the first later ticket with this counter, the one being encoded now left out
      const int got = ml_read(d->mem, g_bs.chk[i].va, c, sizeof c);
      for (uint32_t o = 0; o < BS_HIST; o++) if (g_bs.hist[o].va == g_bs.chk[i].va && g_bs.hist[o].ticket > g_bs.chk[i].ticket && g_bs.hist[o].ticket < ticket && (!later || g_bs.hist[o].ticket < later)) later = g_bs.hist[o].ticket;
      if (got) {
        for (uint32_t k = 0; k < BS_EMIT; k++) if (g_bs.chk[i].seen[k]) {
          if (g_bs.chk[i].touch[k]) g_bs.chk_ok++;
          else if (!c[k]) { g_bs.chk_zero++; if (!later) g_bs.chk_clean++; }
          else if (later) g_bs.chk_over++;
          else if (g_bs.chk_bad++ < 100u) {
            int64_t near = INT64_MAX;   // the nearest other ticket that has a job in reach for the same emitter and the same counter
            for (uint32_t o = 0; o < BS_HIST; o++) if (g_bs.hist[o].va == g_bs.chk[i].va && g_bs.hist[o].touch[k] && g_bs.hist[o].ticket != g_bs.chk[i].ticket) {
              const int64_t w = (int64_t)(g_bs.hist[o].ticket - g_bs.chk[i].ticket); if (llabs(w) < llabs(near)) near = w;
            }
            fprintf(stderr, "[BOOM_SKIP] WRONG: ticket %llu emitter %u, all its jobs were found empty, the game counted %u; nearest other ticket in reach %lld, counter %llx, change of mode %lld tickets before\n",
                    (unsigned long long)g_bs.chk[i].ticket, k, c[k], near == INT64_MAX ? 0ll : (long long)near, (unsigned long long)g_bs.chk[i].va, (long long)(g_bs.chk[i].ticket - g_bs.turned));
          }
        }
      } else g_bs.chk_lost++;
      g_bs.chk[i].on = 0u;
    }
    if (g_bs.chk[i].on && g_bs.chk[i].ticket == ticket) at = i;
  }
  for (uint32_t i = 0; at == BS_LATE && i < BS_LATE; i++) if (!g_bs.chk[i].on) { memset(&g_bs.chk[i], 0, sizeof g_bs.chk[i]); g_bs.chk[i].on = 1u; g_bs.chk[i].ticket = ticket; g_bs.chk[i].mode = g_xn_boom_skip; g_bs.chk[i].va = cnt; at = i; }
  if (at == BS_LATE) { g_bs.chk_lost++; return; }
  if (em < BS_EMIT) { g_bs.chk[at].seen[em] = 1u; if (!empty) g_bs.chk[at].touch[em] = 1u; }
}
static __attribute__((noinline)) int bs_job(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecObject *o, const ExecBind *b, const uint16_t **run, int *near, uint64_t *counter) {
  const uint32_t mode = __atomic_load_n(&g_xn_boom_skip, __ATOMIC_RELAXED);
  if (!g_bs.s) {
    g_bs.s = calloc(BS_SLOTS, sizeof *g_bs.s); g_bs.em = calloc(BS_EMS, sizeof *g_bs.em); g_bs.tw = calloc(BT_TWINS, sizeof *g_bs.tw);
    g_bs.q = dispatch_queue_create("boom boxes", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    g_bs.run = malloc(BS_RUNS * sizeof *g_bs.run);
    if (!g_bs.s || !g_bs.em || !g_bs.tw) { __atomic_store_n(&g_xn_boom_skip, 0u, __ATOMIC_RELAXED); return 0; }
  }
  if (g_bs.mode_was != mode) { g_bs.mode_was = mode; g_bs.turned = d->f->ticket; }
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), n = (uint64_t)x->count[0] * x->count[1] * x->count[2];
  static uint64_t frame_was; const uint64_t frame = xnProf3dFrame();
  if (t0 - g_bs.frame_at > 8000000ull || frame != frame_was) { frame_was = frame; g_bs.frame_at = t0; if (g_bs.ns_frame > g_bs.worst) g_bs.worst = g_bs.ns_frame; g_bs.ns_frame = 0u; }   // the jobs of a frame come close together
  bs_sweep(t0);
  g_bs.frame_at = t0;
  uint32_t em = UINT32_MAX; uint64_t cnt = 0;
  int empty = 0;
  const int late = mode == 1u && btLate(o->boom == 1u, g_bs.ns_frame, BOOM_MS * 1000000ull) && __atomic_load_n(&g_xn_boom_list, __ATOMIC_RELAXED) < 2u;
  g_bs.late += (uint64_t)late;
  empty = bs_look(d, s, x, b, o->boom == 1u, late, t0, &em, &cnt, run, near);
  if (counter) *counter = cnt;
  g_bs.jobs++; g_bs.groups += n;
  if (empty) { g_bs.out++; g_bs.out_groups += n; }
  if (mode >= 2u && o->boom == 1u && em != UINT32_MAX) { if (d->f->ticket != g_bs.turned) bs_check(d, em, cnt, empty); else g_bs.chk_lost++; }
  const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  g_bs.ns += t1 - t0; g_bs.ns_frame += t1 - t0;
  if (t1 - g_bs.t_print > 5000000000ull) {
    if (g_bs.t_print) fprintf(stderr, "[BOOM_SKIP] mode %u jobs %llu groups %llu | %s %llu jobs %llu groups | ran: no boxes %llu, box too young %llu, GPU still writes %llu, unreadable %llu, over the time limit %llu | %.2f us a job, %llu answers of the counting twin used, %llu emitting jobs without one, dearest frame %.0f us, %u pieces, %.0f MB, given back %llu, not made for want of room %llu | check: right zero %llu, touched %llu, WRONG %llu, not checked %llu, right zero read before any later ticket %llu, not zero but read after a later ticket %llu | wild emitters: jobs left out %llu, not bounded because the emitter wasn't readable %llu\n",
      mode, (unsigned long long)g_bs.jobs, (unsigned long long)g_bs.groups, mode == 1u ? "left out" : "would leave out", (unsigned long long)g_bs.out, (unsigned long long)g_bs.out_groups, (unsigned long long)g_bs.nobox, (unsigned long long)g_bs.young,
      (unsigned long long)g_bs.gpu, (unsigned long long)g_bs.unread, (unsigned long long)g_bs.late, g_bs.jobs ? (double)g_bs.ns / 1e3 / (double)g_bs.jobs : 0.0, (unsigned long long)g_bs.twins, (unsigned long long)g_bs.lone, (double)g_bs.worst / 1e3, g_bs.filled, (double)atomic_load_explicit(&g_bs_bytes, memory_order_relaxed) / 1048576.0, (unsigned long long)g_bs.back, (unsigned long long)g_bs.full,
      (unsigned long long)g_bs.chk_zero, (unsigned long long)g_bs.chk_ok, (unsigned long long)g_bs.chk_bad, (unsigned long long)g_bs.chk_lost, (unsigned long long)g_bs.chk_clean, (unsigned long long)g_bs.chk_over, (unsigned long long)g_bs.wild, (unsigned long long)g_bs.blind);
    g_bs.t_print = t1; g_bs.wild = g_bs.blind = g_bs.lone = g_bs.twins = g_bs.jobs = g_bs.groups = g_bs.out = g_bs.out_groups = g_bs.nobox = g_bs.young = g_bs.gpu = g_bs.unread = g_bs.late = g_bs.ns = g_bs.worst = 0u;
  }
  return mode == 1u && empty;
}
static inline int bs_empty(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecObject *o, const ExecBind *b) { return bs_job(d, s, x, o, b, NULL, NULL, NULL); }
