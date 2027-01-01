// See xn_tm_game.h.
//
// Order. The executor takes items in the order they were queued, except behind a queue that waits for a fence or a label. A
// conversion goes to the MAINT queue, so it runs after every GPU write queued before it whose queue does not wait, and every
// title submit queued later waits for it (need_maint_seq). A write behind a wait can run after a conversion that was
// queued later. So such a write is reported twice: when it is queued, and once the executor has passed it.
#include "xn_tm_game.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "exec_dev.h"
#include "exec_upload.h"
#include "gfx_internal.h"
#include "gpu_abi.h"
#include "xn_ra.h"
#include "xn_bc.h"
#include "../exec/xn_tex_levels.h"
#include "xn_prof.h"
#include "xn_tm_again.h"
#include "xn_tm_cost.h"
#include "xn_tm_free.h"
#include "xn_tm_late.h"
#include "xn_tm_guard.h"
#include "xn_tm_tex.h"
#include "xn_hunt.h"
#include "xn_lockmeter.h"

enum { CHUNK_BITS = 12, CHUNK = 1 << CHUNK_BITS, CHUNKS = 1 << 13, HASH = 1 << 16, SURFACES = 1 << 20, SEND = 2048, SAME = 16, LOOK = 64, WORDS_TOLD = 10 };

typedef struct TmRec {
  struct TmRec *next;       // in by_handle, then in dead
  XnTmTex *layout;
  uint64_t va, bytes, stamp;
  uint64_t copied_at;   // last write-back that included this texture, under copy_mu
  uint32_t id, handle, stencil, refs;
  _Atomic uint64_t last_conv;   // the queue position after the last conversion queued for it
  _Atomic uint8_t filled;       // a conversion was queued since its storage was given back
  ExecTextureDesc as;           // what it was made as
  uint8_t by_level;             // its texture has the levels from the first needed one on (execTextureLazyByLevel)
  uint8_t looked;               // for parts without a page (no_page)
  uint8_t listed, ended;        // in `empty`; its record was ended here, not by the game
} TmRec;
#define GONE ((TmRec *)1)       // in recs: the record was ended here
typedef struct { uint64_t consumer; uint32_t id; } Empty;
typedef struct { uint64_t va, bytes, at; } HeldWrite;
typedef struct { GpuConvertJob *v; uint32_t n, cap; } Jobs;
typedef struct Homing { uint64_t lo, hi; struct Homing *next; } Homing;   // guest bytes on their way home
enum { U_SUBMIT, U_ONE, U_EARLY, U_OWNED, U_MAPPED };
typedef struct { int kind; uint64_t lo, hi, first_copy; int copy_hit; } User;

struct XnTmGame {
  uint32_t nleft, left_tex[256];           // lines of left_out; the executor's thread only
  uint32_t left_said;                      // lines of scan_after; the scan worker only
  XnTmOps ops;
  Mem *mem; Tex *tex; Exec *exec; XnTm *tm;
  pthread_mutex_t mu;                      // references, by_handle, dead. Never held over xnTmSync* or xnTmSettle.
  pthread_rwlock_t copy_mu;                // syncs share it from plan through enqueue, a submit has it alone through write-back
  _Atomic uint64_t sync_waits, copy_waits, copy_hits;
  _Atomic uint64_t sync_wait_ns, sync_wait_max, begin_waits, begin_wait_ns, begin_wait_max, pairs, pair_ns, pair_max;
  uint64_t pair_from;                      // ns, when the copies took copy_mu
  _Atomic uint32_t readers;                // threads in op_sync_words, which reads records by id without a reference: bury frees none meanwhile
  TmRec *by_handle[HASH], *dead;
  uint64_t buried;                         // ns, when op_take last looked at `dead`; under mu
  _Atomic(TmRec *) *_Atomic recs[CHUNKS];  // id -> record; an entry stays until no queued conversion can name it
  _Atomic uint64_t *rows;                  // generation << 32 | id
  uint32_t nrows;
  int levels;                              // [TM_LEVELS] counts (xn_tm.h)
  _Atomic uint64_t *raw;                   // a bit per physical page the GPU has written by address
  struct { _Atomic uint64_t va, bytes, frame; } *surf;   // by TexId of the old engine
  _Atomic uint32_t surf_top;               // behind the highest one
  _Atomic uint8_t *loaded;                 // by physical page. Bit 0..3: DirectStorage has filled that 16 KiB part since the GPU last wrote there; LOADED_SURF: a surface was there, never trusted again
  _Atomic uint8_t *drawn;                  // by physical page, a bit per 16 KiB part: a surface may have it newer than guest memory
  pthread_mutex_t home_mu; pthread_cond_t home_cv; Homing *homing;
  _Atomic uint64_t view_home[TEX_HOME_REASONS], compared, differing, skipped;
  pthread_mutex_t held_mu;
  HeldWrite *held; uint32_t nheld, cap_held;
  _Atomic uint32_t nheld_now;
  Empty *empty; uint32_t nempty, cap_empty;       // under mu: records without storage, to be ended when nothing uses them
  Empty *look; uint32_t cap_look;                 // the scan worker's, as the next two
  uint32_t *all; uint32_t cap_all;
  uint8_t *named; uint32_t cap_named;
  int places, by_level;                           // xnTmGameShare
  _Atomic uint32_t *row_tex;                      // by view row: its texture's handle if that is by_level
  _Atomic uint8_t *finest_by;                    // by id: 1 + XN_TM_FIRST_.., 16: counted in finest_seen_later
  _Atomic uint64_t finest[XN_TM_FIRSTS], finest_seen_later;
  _Atomic uint64_t by_level_count, by_level_bytes, by_level_left, by_level_why[XN_TM_HELD_KINDS], left_shows[2][XN_TM_LEFT_KINDS], left_unnamed, left_edit[3];
  // XN_TM_WORDS_..: prev_rows: what each row was before, as `rows`; NULL = off. written: descriptors that were written; lying: in
  // the heaps at the last complete scan; scanning: since then, the worker's.
  _Atomic uint64_t *prev_rows, words_looked, written[XN_TM_WORDS], lying[XN_TM_WORDS], words_told[XN_TM_WORDS][WORDS_TOLD];
  uint64_t scanning[XN_TM_WORDS];
  struct { uint32_t id; _Atomic uint32_t set; } late_who[8]; _Atomic uint32_t late_n;   // the first of late_no_news and late_claims, for the next present; set: 1 no news, 2 claims
  XnTmLate *stores;                                // XNATIVE_MEMGATE=2
  struct GfxDevice *dev;
  pthread_mutex_t free_mu;                        // `free` only; a present must not wait for mu
  XnTmFree *free; int quitting;
  Jobs mapped; uint32_t mapped_at, run_left; int mapped_on;   // the executor's thread only; run_left: edits of a run told at once that are not Done yet
  // For the counters late and late_maybe: per part of a physical page the position of the last write by address; the last positions
  // of ended tickets.
  _Atomic uint64_t *raw_at, ended_at[8], late, late_maybe;
  _Atomic uint32_t ended_n, long_waits, no_page_told;
  _Atomic uint64_t no_page, no_page_parts, same_surface, barrier_waits, barrier_ns, barrier_max_ns, taken, late_no_news, late_claims, shared, refused, jobs, job_bytes, early, conservative, exports, homes, homed, home_refused, home_unseen, home_spared, home_made, claims_kept, home_skipped, behind_write, skipped_behind_write, newer_asked, newer_yes, home_ns, home_max_ns, copied, writebacks, splits, copied_up, held_writes, reported_again,
      given_back, kept, freed_bytes, real_live, real_dead, real_f3d, tiny_count, tiny_bytes, ended, waiting, ended_use, sync_ns, sync_max_ns,
      dead_count[XN_TM_DEAD_KINDS], dead_bytes[XN_TM_DEAD_KINDS];
};
#define ADD(x, n) atomic_fetch_add_explicit(&g->x, (n), memory_order_relaxed)

static void *grow(void *p, uint32_t *cap, uint32_t need, size_t size) {
  if (need <= *cap) return p;
  uint32_t c = *cap ? *cap : 256;
  while (c < need) c *= 2;
  if (!(p = realloc(p, (size_t)c * size))) abort();
  *cap = c;
  return p;
}

static _Atomic(TmRec *) *rec_at(XnTmGame *g, uint32_t id, int make) {
  if (id >> CHUNK_BITS >= CHUNKS) return NULL;
  _Atomic(TmRec *) *c = atomic_load_explicit(&g->recs[id >> CHUNK_BITS], memory_order_acquire);
  if (!c && make) {   // with mu held
    if (!(c = calloc(CHUNK, sizeof *c))) abort();
    atomic_store_explicit(&g->recs[id >> CHUNK_BITS], c, memory_order_release);
  }
  return c ? &c[id & (CHUNK - 1)] : NULL;
}
static TmRec *rec_get(XnTmGame *g, uint32_t id) {
  _Atomic(TmRec *) *p = rec_at(g, id, 0);
  TmRec *r = p ? atomic_load_explicit(p, memory_order_seq_cst) : NULL;   // seq_cst: see bury; on this processor it costs what acquire costs
  return r == GONE ? NULL : r;
}
static void list_empty(XnTmGame *g, TmRec *r) {   // with mu held
  if (r->listed) return;
  r->listed = 1;
  g->empty = grow(g->empty, &g->cap_empty, g->nempty + 1, sizeof *g->empty);
  g->empty[g->nempty++] = (Empty){.id = r->id};
}
static uint32_t hash(uint32_t h) { return h * 2654435761u >> 16; }

// the owner's host
static uint32_t h_due(void *ctx, uint32_t id) { return xnTmDue(((XnTmGame *)ctx)->tm, id); }
static uint32_t h_page_at(void *ctx, uint64_t va) { return xnTmGuardPageAt(((XnTmGame *)ctx)->mem, va); }
static void h_protect(void *ctx, const XnTmArm *arm, uint32_t n) { xnTmGuardProtect(((XnTmGame *)ctx)->mem, arm, n); }

static _Thread_local Jobs t_jobs;   // kept per thread, grown as needed

// Queues nothing. A write-back in the queue can land on bytes that were written after it was asked for, and the old path has none
// here. op_home brings the bytes back where the old path does. What is still asked for here was only named: it is converted from
// guest memory as it is, and the surface stays the newest for whoever reads the memory.
static void h_export(void *ctx, const XnTmSpan *span, uint32_t n) { XnTmGame *g = ctx; (void)span; ADD(exports, n); }

static int covers(void *tm, uint32_t page, uint32_t part) { return xnTmCovers(tm, page, part); }   // texSetOutside

static int raw_page(XnTmGame *g, uint32_t p) {
  return p < MEM_PHYS_PAGES && atomic_load_explicit(&g->raw[p >> 6], memory_order_relaxed) >> (p & 63) & 1;
}
enum { LOADED_SURF = 0x80 };
static int raw_range(XnTmGame *g, uint64_t lo, uint64_t hi) {
  for (uint64_t va = lo & ~0x3fffull; va < hi; va += 0x4000) {
    const uint32_t pg = xnTmGuardPageAt(g->mem, va);
    if (!raw_page(g, pg)) continue;
    const uint8_t v = atomic_load(&g->loaded[pg]);
    if (v & LOADED_SURF || !(v >> (va >> 14 & 3) & 1)) return 1;
  }
  return 0;
}
// DirectStorage fills these bytes. A part counts only if the GPU's last write there has ended: then the conversion needs no wait for it.
// op_wrote stamps raw_at before it takes the bit away, so of two at the same time one sees the other.
void xnTmGameLoadedPage(XnTmGame *g, uint32_t pg, uint32_t offset, uint32_t bytes) {
  if (!g || pg >= MEM_PHYS_PAGES || !raw_page(g, pg)) return;
  const uint64_t passed = execExecutedArrival(g->exec);
  for (uint32_t k = (offset + 0x3fff) >> 14; k < 4 && (k + 1) << 14 <= offset + bytes; k++) {
    atomic_fetch_or(&g->loaded[pg], (uint8_t)(1u << k));
    if (atomic_load(&g->raw_at[(uint64_t)pg * 4 + k]) > passed) atomic_fetch_and(&g->loaded[pg], (uint8_t)~(1u << k));
  }
}
void xnTmGameLoaded(XnTmGame *g, uint64_t va, uint64_t bytes) {
  for (uint64_t at = va, end = va + bytes, to; g && at < end; at = to) {
    to = (at & ~(MEM_PAGE - 1)) + MEM_PAGE;
    if (to > end) to = end;
    xnTmGameLoadedPage(g, xnTmGuardPageAt(g->mem, at), (uint32_t)(at & (MEM_PAGE - 1)), (uint32_t)(to - at));
  }
}
// A write of the GPU is queued. Behind note_raw.
static void not_loaded(XnTmGame *g, uint64_t va, uint64_t bytes, int surface) {
  for (uint64_t p = va & ~0x3fffull; p < va + bytes; p += surface ? MEM_PAGE - (p & (MEM_PAGE - 1)) : 0x4000) {
    const uint32_t pg = xnTmGuardPageAt(g->mem, p);
    if (pg >= MEM_PHYS_PAGES) continue;
    const uint8_t v = atomic_load(&g->loaded[pg]), bit = (uint8_t)(1u << (p >> 14 & 3));
    if (surface) { if (!(v & LOADED_SURF)) atomic_fetch_or(&g->loaded[pg], (uint8_t)LOADED_SURF); }
    else atomic_fetch_and(&g->loaded[pg], (uint8_t)~bit);
  }
}
static void range_jobs(XnTmGame *g, const XnTmRange *r, Jobs *out, User *u) {
  const TmRec *rec = rec_get(g, r->id);
  if (!rec) { fprintf(stderr, "[RED] texmem: a conversion of texture %u, which has no record\n", r->id); return; }
  for (;;) {
    const uint32_t k = xnTmTexJobs(rec->layout, r, rec->stencil, out->v + out->n, out->cap - out->n);
    if (k <= out->cap - out->n) {
      uint32_t at = out->n, left_out = 0;
      for (uint32_t i = 0; i < k; i++) {
        GpuConvertJob j = out->v[out->n + i];
        if (rec->by_level && !(r->mips >> (j.level < 15 ? j.level : 15) & 1)) { left_out++; continue; }   // its bytes only lie in the same 16 KiB
        j.param[5] |= EXEC_CONV_P5_LEAVE;
        out->v[at++] = j;
      }
      if (u && u->first_copy && at > out->n && rec->copied_at >= u->first_copy) u->copy_hit = 1;
      out->n = at;
      if (left_out) ADD(by_level_left, left_out);
      return;
    }
    out->v = grow(out->v, &out->cap, out->n + k, sizeof *out->v);
  }
}
// XNATIVE_MEMGATE=1, once for each record, at its first conversion: which parts of its named levels have no page now? One that an edit in
// the queue is about to bring counts too.
static void no_page(XnTmGame *g, const XnTmRange *r) {
  TmRec *rec = rec_get(g, r->id);
  if (!rec || rec->looked) return;
  rec->looked = 1;
  const uint32_t n = xnTmTexMips(rec->layout, NULL, 0);
  XnTmMip *m = malloc((n ? n : 1) * sizeof *m);
  if (!m) abort();
  xnTmTexMips(rec->layout, m, n);
  uint32_t parts = 0;
  XnTmMip first = {0};
  uint64_t first_at = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (rec->by_level && !(r->mips >> (m[i].mip < 15 ? m[i].mip : 15) & 1)) continue;
    for (uint64_t at = r->va + m[i].at, end = at + m[i].bytes; at < end; at = (at / MEM_PAGE + 1) * MEM_PAGE)
      if (xnTmGuardPageAt(g->mem, at) == MEM_NONE && !parts++) first = m[i], first_at = at - r->va;
  }
  free(m);
  if (!parts) return;
  ADD(no_page, 1); ADD(no_page_parts, parts);
  if (atomic_fetch_add_explicit(&g->no_page_told, 1, memory_order_relaxed) < 16) {
    fprintf(stderr, "[TM_NO_PAGE] f3d=%llu texture=%u %ux%u format=%u type=%u levels=%u slices=%u by_level=%u: %u pieces up to 64 KiB have no page, the first: level %u slice %u, byte %llu of %llu, at 0x%llx\n", (unsigned long long)xnProf3dFrame(), rec->handle,
            rec->as.width, rec->as.height, rec->as.format, rec->as.type, rec->as.levels, rec->as.slices, rec->by_level, parts, first.mip, first.slice, (unsigned long long)first_at, (unsigned long long)rec->bytes, (unsigned long long)(r->va + first_at));
    execTextureTellPlace(g->exec, rec->handle);
  }
}
static uint64_t cost_t0(void) { return xnTmCost() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0; }
static void cost_end(int step, uint64_t t0) { if (t0) xnTmCost()->step(step, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0); }
static void send(XnTmGame *g, Jobs *j, User *u, int raw) {
  const uint64_t t0 = u->kind == U_SUBMIT ? cost_t0() : 0;
  for (uint32_t i = 0; i < j->n; i++) ADD(job_bytes, j->v[i].bytes);
  ADD(jobs, j->n);
  if (raw) ADD(conservative, j->n);
  else if (u->kind == U_EARLY || u->kind == U_ONE) ADD(early, j->n);
  for (uint32_t i = 0, n; i < j->n; i += n) {
    const GpuConvertJob *v = j->v + i;
    n = j->n - i < SEND ? j->n - i : SEND;
    while (i + n < j->n && v[n].texture == v[n - 1].texture) n++;   // a texture's in one piece: a level is shown once its jobs have run
    if (u->kind == U_OWNED) {
      const uint64_t s = execConvertMaintOwned(g->exec, v, n);
      if (s) { if (!u->lo) u->lo = s; u->hi = s; }
    }
    // Bytes the GPU wrote: earlier readers of the copy are ordered by barriers, not by a fence the CPU waited for, so the
    // conversion has to wait for them itself, and it must not run ahead of the queued write.
    else if (raw) execConvertMaintUploadGpuEnded(g->exec, v, n);
    else if (u->kind == U_ONE) execConvertMaintRevive(g->exec, v, n);
    else if (u->kind == U_EARLY) execConvertMaintEarlyRo(g->exec, v, n);
    else execConvertMaintUpload(g->exec, v, n);
  }
  j->n = 0;
  cost_end(XN_COST_SEND, t0);
}
// The conversions are queued, or are part of the page edit that runs now. The owner says `handed` only after this, so until then
// it does not offer the storage.
static void note_queued(XnTmGame *g, const XnTmRange *r, uint32_t n) {
  const uint64_t at = execArrivalEpoch(g->exec);
  uint32_t last = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (r[i].id == last) continue;
    TmRec *rec = rec_get(g, last = r[i].id);
    if (!rec) continue;
    uint64_t was = atomic_load_explicit(&rec->last_conv, memory_order_relaxed);
    while (at > was && !atomic_compare_exchange_weak_explicit(&rec->last_conv, &was, at, memory_order_release, memory_order_relaxed)) {}
    atomic_store_explicit(&rec->filled, 1, memory_order_release);
  }
}
static void count_again(XnTmGame *g, const XnTmRange *r, uint32_t n) {
  const uint64_t t0 = xnProfNowNs();
  for (uint32_t i = 0; i < n; i++)
    for (uint64_t at = r[i].va + r[i].lo, end = r[i].va + r[i].hi, to; at < end; at = to) {
      to = (at / 16384 + 1) * 16384;
      if (to > end) to = end;
      xnTmAgainConvert(h_page_at(g, at), at / 16384 & 3, at, (uint32_t)(to - at));
    }
  xnTmAgainSpent(xnProfNowNs() - t0);
}
// Levels that only a scan found are told here. A level with a page gets there by its conversion anyway.
static void tell_first(XnTmGame *g, const XnTmRange *r, uint32_t n) {
  uint32_t last = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (r[i].id == last) continue;
    const TmRec *rec = rec_get(g, last = r[i].id);
    if (!rec || !rec->by_level) continue;
    const uint32_t first = xnTmFirstMip(g->tm, last, 1);
    if (first != UINT32_MAX) execTextureFirst(g->exec, r[i].handle, first, 0);
  }
}
static void h_convert(void *ctx, const XnTmRange *r, uint32_t n, uint32_t why, void *user) {
  XnTmGame *g = ctx;
  if (g->by_level) tell_first(g, r, n);
  if (__builtin_expect(g_xn_tm_again, 0)) count_again(g, r, n);
  if (__builtin_expect(g_xn_levels_check, 0)) for (uint32_t i = 0; i < n; i++) no_page(g, &r[i]);
  if (why == XN_TM_MAPPED) {   // handed to the executor by xnTmGameMapped, right behind the edit
    const uint32_t from = g->mapped.n;
    for (uint32_t i = 0; i < n; i++) range_jobs(g, &r[i], &g->mapped, NULL);
    for (uint32_t i = from; i < g->mapped.n; i++) ADD(job_bytes, g->mapped.v[i].bytes);
    execConvertExpect(g->mapped.v + from, g->mapped.n - from);
    ADD(jobs, g->mapped.n - from);
    note_queued(g, r, n);
    return;
  }
  User none = {.kind = U_SUBMIT}, *u = user ? user : &none;
  Jobs *j = &t_jobs;
  // Asked once for each range: a load on another thread can change the answer, and a range asked twice could go neither way.
  static _Thread_local uint8_t *is_raw;
  static _Thread_local uint32_t cap_raw;
  is_raw = grow(is_raw, &cap_raw, n, 1);
  for (uint32_t i = 0; i < n; i++) is_raw[i] = (uint8_t)raw_range(g, r[i].va + r[i].lo, r[i].va + r[i].hi);
  for (int raw = 0; raw < 2; raw++) {
    j->n = 0;
    for (uint32_t i = 0; i < n; i++)
      if (is_raw[i] == raw) range_jobs(g, &r[i], j, u);
    if (j->n) send(g, j, u, raw);
#ifdef XN_TM_HALFWAY
    if (!raw) XN_TM_HALFWAY();   // test_tm_writes.c: another thread loads right here
#endif
  }
  note_queued(g, r, n);
}
// All storage behind h goes back; the handle and its view rows stay. The GPU has ended everything that may use it, see
// XnTmFreeHost.executed. 0 = not now, or this kind of texture cannot.
static int storage_back(XnTmGame *g, uint32_t h, uint32_t stencil) {
  uint64_t bytes = 0;
  if (stencil || !g->places) return 0;
  execTexturePhysBytes(g->exec, &h, 1, &bytes);
  if (!execStorageRelease(g->exec, h)) return 0;
  ADD(freed_bytes, bytes);
  return 1;
}
// Nothing before the first needed level is needed any more. Asked twice: a finer one that is named in between is told either by
// op_name, after the first line, or here.
static void fewer_levels(XnTmGame *g, uint32_t id, uint32_t handle) {
  execTextureFirst(g->exec, handle, xnTmFirstMip(g->tm, id, 0), 1);
  const uint32_t first = xnTmFirstMip(g->tm, id, 0);
  if (first != UINT32_MAX) execTextureFirst(g->exec, handle, first, 0);
}
// On the scan worker, `turn` held. No thread that holds mu waits for the owner.
static int h_release(void *ctx, uint32_t id, uint32_t handle) {
  XnTmGame *g = ctx;
  int ok = 0;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  TmRec *r = rec_get(g, id);
  if (r && r->refs && r->handle == handle &&
      atomic_load_explicit(&r->last_conv, memory_order_acquire) <= execExecutedArrival(g->exec) && storage_back(g, handle, r->stencil)) {
    ok = 1;
    atomic_store_explicit(&r->filled, 0, memory_order_release);
    if (r->by_level) fewer_levels(g, id, handle);
    list_empty(g, r);
  }
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  if (ok) ADD(given_back, 1); else ADD(kept, 1);
  return ok;
}

static _Thread_local int t_edit;   // in xnTmMapped
// On the scan worker, `turn` held: until this returns nobody plans a conversion, so one that makes a tile again is queued behind it.
// All work that may sample these mips has ended (xn_tm_free.c), and no conversion of the texture is on its way to the queue. What
// the levels had is converted again before the work that names them.
static void h_drop(void *ctx, const XnTmRange *range, uint32_t n) {
  XnTmGame *g = ctx;
  if (t_edit) return;   // these lost their page; see XnTmHost.drop
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  for (uint32_t i = 0; i < n; i++) {
    const TmRec *r = rec_get(g, range[i].id);
    if (!r || !r->refs || r->handle != range[i].handle) continue;
    // Made anew without its first levels; all work that used them has ended.
    if (r->by_level && (!i || range[i - 1].id != range[i].id)) fewer_levels(g, r->id, r->handle);
  }
  xnLockDrop(&g->mu, XN_LK_TMGAME);
}

// what a surface has newer than guest memory
static void note_drawn(XnTmGame *g, uint64_t va, uint64_t bytes) {
  for (uint64_t p = va & ~0x3fffull; p < va + bytes; p += 0x4000) {
    const uint32_t pg = xnTmGuardPageAt(g->mem, p);
    if (pg < MEM_PHYS_PAGES) atomic_fetch_or_explicit(&g->drawn[pg], (uint8_t)(1u << (p >> 14 & 3)), memory_order_acq_rel);
  }
}
static uint32_t drawn_at(XnTmGame *g, uint64_t part) {   // the part's bit, 0 when no surface has it newer
  const uint32_t pg = xnTmGuardPageAt(g->mem, part);
  return pg < MEM_PHYS_PAGES ? atomic_load_explicit(&g->drawn[pg], memory_order_acquire) & 1u << (part >> 14 & 3) : 0;
}
// Is a write by address to this part still in a queue? *passed: 0, or what the executor has executed. Never too few, but for a write that
// another thread has queued and not reported yet; too many, for a write of a few bytes counts for the whole part.
static int write_queued(XnTmGame *g, uint64_t part, uint64_t *passed) {
  const uint32_t pg = xnTmGuardPageAt(g->mem, part);
  if (pg >= MEM_PHYS_PAGES) return 0;
  const uint64_t at = atomic_load_explicit(&g->raw_at[(uint64_t)pg * 4 + (part >> 14 & 3)], memory_order_relaxed);
  if (at && !*passed) *passed = execExecutedArrival(g->exec);
  return at > *passed;
}
// [va, va + bytes) as a read-only texture of the old engine, for a moment: adding one is how the old path brings bytes home
// (tex_store.c, current). It waits for the surfaces that have them newer, writes them back, CPU writes that wait there included, and
// takes the claim from those surfaces, so nothing writes their bytes a second time. 0 = refused.
static int visit(void *ctx, uint64_t va, uint64_t bytes) {
  XnTmGame *g = ctx;
  enum { TEXEL = 16, ROWS = 16384 };   // a linear texture of 16 byte texels; its rows are 16 KiB, or 256 bytes for the rest
  for (uint64_t n; bytes; va += n, bytes -= n) {
    const uint64_t row = bytes >= 16384 ? 16384 : 256, rows = bytes / row < ROWS ? bytes / row : ROWS;
    n = row * rows;
    const TexDesc d = {.format = 3, .dimension = 2, .width = (uint32_t)row / TEXEL, .height = (uint32_t)rows, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
    TexFormat f; char why[96];
    if (texFormat(d.format, &f, why) != TEX_OK) return 0;
    // Its own handle: another thread's sync may queue a conversion into it before it is gone, and texRemove releases it.
    const ExecTextureDesc t = {f.metal, 2, d.width, d.height, 1, 1, 1, 1, 1};
    const ExecHandle h = execTextureLazy(g->exec, &t);
    TexId id = 0;
    if (!h) return 0;
    if (texAdd(g->tex, &d, va, h, 0, 0, &id) != TEX_OK) { execReleaseAfterQueued(g->exec, h); return 0; }
    texRemove(g->tex, id, 0);
  }
  return 1;
}
// When there can be no visitor: the surfaces lose their claim on [va, va + bytes) all the same, or their old pixels could later be
// written over newer bytes. A CPU read brings the pixels home first, in every state a part can be in, and needs no texture; where the
// game may not read the page, they are lost. Not a CPU write: that leaves the surface a snapshot, out of which the next texture made
// here has the surface written back once more.
static void take_claim(XnTmGame *g, uint64_t va, uint64_t bytes) {
  for (uint64_t at = va, end = va + bytes, n; at < end; at += n) {
    n = (at | (MEM_PAGE - 1)) + 1 - at;
    if (n > end - at) n = end - at;
    if (xnTmGuardPageAt(g->mem, at) >= MEM_PHYS_PAGES) continue;
    if (memHostBegin(g->mem, at, n, MEM_R, NULL)) memHostEnd(g->mem, at, n);
    texCommitGpuRawRange(g->tex, at, n);    // as if written back
    texRetire(g->tex, at, n);               // the same for surfaces that were removed
    texInvalidateRawRange(g->tex, at, n);   // and written by address since
    if (texExportGpuRawRange(g->tex, at, n, NULL, 0) && ADD(claims_kept, 1) < 8) fprintf(stderr, "[RED] texmem: a surface keeps its claim on %llx+%llx\n", (unsigned long long)at, (unsigned long long)n);
  }
}
static void queue_home(void *ctx, const GpuConvertJob *jobs, uint32_t n, ExecConvertCommitFn ended, void *arg) {
  XnTmGame *g = ctx;
  execConvertHome(g->exec, jobs, n, ended, arg);
}
static void note_home(void *ctx, uint64_t va, uint64_t bytes, int failed) {
  XnTmGame *g = ctx;
  if (failed) {
    if (!texSurfaceNewer(g->tex, va, bytes)) return;
    note_drawn(g, va, bytes);
  }
  xnTmWroteSpan(g->tm, va, bytes, failed ? XN_TM_W_SURFACE : XN_TM_W_CPU, 0);
}
// The bytes of texture `id` come home from the surfaces that have them newer. The old path does this
// (texRevive, texAddOrJoin) when a texture is made, when a view of it is made, and before a command that uses it without a view; so
// it is called there. The caller holds neither gfxLock nor g->mu.
//
// Only the parts that a surface has newer now. `drawn` also says so of a part that has been home since, for a CPU access: the surface is
// not asked for that one again, or it would write its pixels over whatever is queued to go there. texRevive asks the same: its
// texture has no `Stale` part then.
//
// HOME_LEVELS: only the parts with bytes of the levels `mips`. The game makes a texture in its full size while its finest levels have no
// memory of their own: they lie at the end of the layout, and there another resource may live, often a surface that is drawn in every
// frame. No view shows those levels, so nobody can miss their bytes; the surface keeps them, and its bits, for the first view that does.
uint32_t g_xn_home_levels = 1;      // XNATIVE_HOME_LEVELS=0 or HOME_LEVELS 0 in a control script: bring home all levels
uint32_t g_xn_home_async;
static int levels_on(void) { return __atomic_load_n(&g_xn_home_levels, __ATOMIC_RELAXED) != 0; }
typedef struct { const XnTmMip *v; uint32_t n; } Mips;
static Mips mips_of(const TmRec *r) {   // the calling thread's, until its next call
  static _Thread_local XnTmMip *v; static _Thread_local uint32_t cap;
  const uint32_t n = xnTmTexMips(r->layout, NULL, 0);
  v = grow(v, &cap, n, sizeof *v);
  xnTmTexMips(r->layout, v, n);
  return (Mips){v, n};
}
static int shows(const Mips *m, uint32_t mips, uint64_t lo, uint64_t hi) {   // do the texture's bytes [lo, hi) hold any of these levels?
  for (uint32_t i = 0; i < m->n; i++) if (mips >> (m->v[i].mip & 31) & 1 && m->v[i].at < hi && lo < m->v[i].at + m->v[i].bytes) return 1;
  return 0;
}
static const char for_view[] = "a view";
static uint64_t home(XnTmGame *g, uint32_t id, uint32_t mips, const char *who) {
  static _Thread_local uint8_t *had; static _Thread_local uint32_t cap;   // per part: it was drawn, and its bit is ours to put back
  const TmRec *r = rec_get(g, id);   // the caller's resource keeps it
  if (!r) return 0;
  const int some = levels_on() && (mips & ((1u << r->as.levels) - 1u)) != (1u << r->as.levels) - 1u;
  Mips m = {0};
  const uint64_t va = r->va, end = (r->va + r->bytes + 255) & ~255ull, base = va & ~0x3fffull;
  uint64_t lo = 0, hi = 0, t0 = 0, passed = 0; int spared = 0;
  for (uint64_t p = base; p < end; p += 0x4000) {
    if (!drawn_at(g, p)) continue;
    const uint64_t a = p < va ? va : p, b = p + 0x4000 > end ? end : p + 0x4000;
    if (some) {
      if (!m.v) m = mips_of(r);
      if (!shows(&m, mips, a - va, b - va)) { ADD(home_unseen, 1); if (!spared) spared = texSurfaceNewer(g->tex, a, b - a) != 0; continue; }
    }
    if (!texSurfaceNewer(g->tex, a, b - a)) {
      if (b - a < 0x4000) { xnHuntCase(XN_HUNT_A24, a, b - a); continue; }   // somebody else may have the rest of the part: its bit stays
      const uint32_t pg = xnTmGuardPageAt(g->mem, p), bit = 1u << (p >> 14 & 3);
      if (pg >= MEM_PHYS_PAGES) continue;
      atomic_fetch_and_explicit(&g->drawn[pg], (uint8_t)~bit, memory_order_acq_rel);
      if (!texSurfaceNewer(g->tex, a, b - a)) {   // a draw is known to the old engine before it sets the bit
        ADD(home_skipped, 1);
        if (write_queued(g, p, &passed)) ADD(skipped_behind_write, 1);
        xnTmWroteSpan(g->tm, a, b - a, XN_TM_W_CPU, 0);
        continue;
      }
      atomic_fetch_or_explicit(&g->drawn[pg], (uint8_t)bit, memory_order_acq_rel);
    }
    if (!hi) lo = a;
    hi = b;
  }
  if (spared && !hi) ADD(home_spared, 1);   // without HOME_LEVELS the caller would have waited here
  Homing me = {lo, hi, NULL};
  uint64_t other_ns = 0;
  g_xn_home_wait = (XnHomeWait){.on = 1};
  if (hi) {   // known to the others before the first bit goes
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    // Only views start an export. A descriptor or command using those levels may find it on the queue already.
    const uint32_t mode = mips != UINT32_MAX ? __atomic_load_n(&g_xn_home_async, __ATOMIC_RELAXED) : 0;
    pthread_mutex_lock(&g->home_mu);
    me.next = g->homing; g->homing = &me;
    pthread_mutex_unlock(&g->home_mu);
    ADD(homes, 1);
    const uint64_t first = lo & ~0x3fffull;
    const uint32_t n = (uint32_t)((hi - first + 0x3fff) >> 14);
    had = grow(had, &cap, n, 1);
    // The bits go first: a draw that is marked while we wait sets them again.
    for (uint32_t i = 0; i < n; i++) {
      const uint64_t p = first + i * 0x4000ull;
      const uint32_t pg = xnTmGuardPageAt(g->mem, p), bit = 1u << (p >> 14 & 3);
      const int whole = p >= va && p + 0x4000 <= end;
      had[i] = drawn_at(g, p) != 0 && (!some || shows(&m, mips, p < va ? 0 : p - va, (p + 0x4000 > end ? end : p + 0x4000) - va));
      if (had[i] && whole) had[i] = (atomic_fetch_and_explicit(&g->drawn[pg], (uint8_t)~bit, memory_order_acq_rel) & bit) != 0;
    }
    for (uint32_t i = 0, k; i < n; i = k) {
      k = i + 1;
      if (!had[i]) continue;
      while (k < n && had[k]) k++;
      const uint64_t from = first + i * 0x4000ull, to = first + k * 0x4000ull, a = from < lo ? lo : from, b = to > hi ? hi : to;
      for (uint64_t p = from; p < to; p += 0x4000) if (write_queued(g, p, &passed)) ADD(behind_write, 1);
      int queued = 0;
      if (mode) {
        TexHomeCheck check = {0};
        const uint32_t why = texHomeView(g->tex, a, b - a, g, who == for_view ? queue_home : NULL, note_home,
                                         mode == 2 && who == for_view ? visit : NULL, &check);
        queued = why == TEX_HOME_OK || why == TEX_HOME_JOINED || why == TEX_HOME_CHECKED;
        if (who == for_view) ADD(view_home[why], 1);
        static _Atomic uint32_t told;   // each of these was a wait
        if (who == for_view && atomic_load_explicit(&told, memory_order_relaxed) < 128 && atomic_fetch_add(&told, 1) < 128)
          fprintf(stderr, "[HOME_ASYNC] f3d=%llu %llx+%llx %s (way %u, %.2f ms)\n", (unsigned long long)xnProf3dFrame(), (unsigned long long)a, (unsigned long long)(b - a),
                  ((const char *const[]){"queued", "waits: busy", "waits: shared", "waits: merge", "waits: mapping", "waits: other", "joined", "compared"})[why], mode,
                  (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6);
        if (mode == 2) { ADD(compared, check.compared); ADD(differing, check.differing); ADD(skipped, check.skipped); }
      }
      const int ok = queued || visit(g, a, b - a);
      if (!ok && ADD(home_refused, 1) < 8) fprintf(stderr, "[TEXMEM] a surface's bytes at %llx+%llx could not be brought back\n", (unsigned long long)a, (unsigned long long)(b - a));
      if (!ok) take_claim(g, a, b - a);
      // Still newer in a surface: drawn since, or the visitor was taken for the surface itself. Either way it is asked for again.
      const int again = ok && texSurfaceNewer(g->tex, a, b - a);
      if (again) note_drawn(g, a, b - a);
      if (ok && !queued) ADD(homed, k - i);
      if (!queued) xnTmWroteSpan(g->tm, a, b - a, XN_TM_W_CPU, 0);
    }
  }
  pthread_mutex_lock(&g->home_mu);
  if (hi) {
    Homing **pp = &g->homing;
    while (*pp != &me) pp = &(*pp)->next;
    *pp = me.next;
    pthread_cond_broadcast(&g->home_cv);
  }
  // Another thread has taken the bits of the same bytes and still waits for them. (The old engine: WaitTurn.) Ours are done, and off
  // the list, so two threads cannot wait for each other.
  for (const Homing *h = g->homing; h;) {
    if (h->lo < end && va < h->hi) {
      if (!t0) { t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); ADD(homes, 1); }
      const uint64_t w0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      pthread_cond_wait(&g->home_cv, &g->home_mu);
      other_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w0;
      h = g->homing;
    } else h = h->next;
  }
  pthread_mutex_unlock(&g->home_mu);
  g_xn_home_wait.on = 0;
  if (!t0) return 0;
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  ADD(home_ns, ns);
  if (ns >= 5000000 && ADD(long_waits, 1) < 64) {
    const XnHomeWait *w = &g_xn_home_wait;
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    const uint64_t frame = w->surface && w->surface < SURFACES && atomic_load(&g->surf[w->surface].va) == w->va ? atomic_load(&g->surf[w->surface].frame) : 0;
    fprintf(stderr, "[TEXMEM] a wait of %.1f ms at f3d=%llu, thread %s, for %s: texture %llx+%llx %ux%u dxgi=%u levels=%u view_mips=0x%x, surface %ux%u dxgi=%u (%s, %llx+%llx, hit=%llx..%llx last_f3d=%llu gen=%llu epoch=%llu poison=%d), %u conversions; "
            "%.1f ms until the executor took them, %.1f ms until ticket %llu ended (%llu had ended before), %.1f ms for another user of the pages, "
            "%.1f ms for a thread bringing the same bytes\n", ns / 1e6, (unsigned long long)xnProf3dFrame(), name[0] ? name : "?", who,
            (unsigned long long)va, (unsigned long long)r->bytes, r->as.width, r->as.height, xnTmTexFormat(r->layout), r->as.levels, mips, w->width, w->height, w->format,
            w->removed ? "given up" : "still there", (unsigned long long)w->va, (unsigned long long)w->bytes,
            (unsigned long long)(w->last ? w->first : lo), (unsigned long long)(w->last ? w->last - 1 : hi ? hi - 1 : 0), (unsigned long long)frame,
            (unsigned long long)w->gen, (unsigned long long)w->epoch, w->poison, w->jobs, w->take_ns / 1e6, w->end_ns / 1e6,
            (unsigned long long)w->ticket, (unsigned long long)w->ended, w->turn_ns / 1e6, other_ns / 1e6);
  }
  uint64_t top = atomic_load_explicit(&g->home_max_ns, memory_order_relaxed);
  while (ns > top && !atomic_compare_exchange_weak_explicit(&g->home_max_ns, &top, ns, memory_order_relaxed, memory_order_relaxed)) {}
  return ns;
}
static void op_home(XnTmGame *g, uint32_t id, uint32_t mips) {
  if (mips == XN_TM_COPY_OVER) home(g, id, mips, "a copy over a surface");
  else home(g, id, mips, for_view);
}
static void op_barrier(XnTmGame *g, uint32_t id) {
  const uint64_t ns = home(g, id, UINT32_MAX, "an aliasing barrier");
  if (!ns) return;
  ADD(barrier_waits, 1); ADD(barrier_ns, ns);
  uint64_t m = atomic_load_explicit(&g->barrier_max_ns, memory_order_relaxed);
  while (ns > m && !atomic_compare_exchange_weak_explicit(&g->barrier_max_ns, &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
}
// CopyDescriptors: texRevive runs there only for a texture that has CPU bytes to take (texHasMappedCpu), and then brings home
// what surfaces have. So: something drawn, and something else that is out of date.
static int home_with_cpu(XnTmGame *g, uint32_t id) {
  const TmRec *r = rec_get(g, id);
  if (!r) return 0;
  int drawn = 0, other = 0;
  uint32_t i = r->va >> 14 & 3;   // the owner counts the parts from the start of the page
  for (uint64_t p = r->va & ~0x3fffull; p < r->va + r->bytes && !(drawn && other); p += 0x4000, i++) {
    if (xnTmGuardPageAt(g->mem, p) >= MEM_PHYS_PAGES) continue;
    if (drawn_at(g, p)) drawn = 1;
    else if (!other) other = !xnTmClaimVer(g->tm, r->handle, i);
  }
  return drawn && other;
}

// textures
// Records whose id no queued conversion can name any more. With mu held. The slot is emptied before `readers` is looked at, and a
// reader counts itself before it looks at a slot: so it finds the slot empty, or the record stays until a later call.
static void bury(XnTmGame *g) {
  if (!g->dead) return;
  const uint64_t passed = execExecutedArrival(g->exec);
  for (TmRec **pp = &g->dead, *r; (r = *pp);) {
    if (r->stamp > passed) { pp = &r->next; continue; }
    atomic_store_explicit(rec_at(g, r->id, 0), r->ended ? GONE : NULL, memory_order_seq_cst);
    if (atomic_load_explicit(&g->readers, memory_order_seq_cst)) { pp = &r->next; continue; }
    *pp = r->next;
    xnTmTexFree(r->layout);
    free(r);
  }
}

// The textures that start at the first needed level (xnBcByLevel), for [TM_LEVELS].
static void watch_levels(XnTmGame *g, uint32_t id, const ExecTextureDesc *t, const XnTmMip *mips, uint32_t n) {
  const uint32_t slices = t->slices ? t->slices : 1;
  if (!xnBcByLevel(t->format, t->type, t->width, t->height, t->levels, slices, t->samples ? t->samples : 1, t->usage, NULL)) return;
  uint64_t bytes[16] = {0};
  uint32_t pieces[16] = {0};
  for (uint32_t k = 0; k < t->levels && k < 16; k++) {
    const uint32_t w = t->width >> k, h = t->height >> k;
    const uint64_t b = xnBcBytes(t->format, w ? w : 1, h ? h : 1, 1, 1);
    bytes[k] = b * slices;
    pieces[k] = (uint32_t)((b + 16383) / 16384) * slices;
  }
  xnTmLevelsWatch(g->tm, id, mips, n, bytes, pieces);
}
static int op_take(XnTmGame *g, const TexDesc *d, uint64_t va, const ExecTextureDesc *t, uint32_t stencil_metal, uint32_t *id,
                   ExecHandle *tex, ExecHandle *stencil) {
  uint64_t key[4];
  if (!va || !xnTmTexKey(d, key)) { ADD(refused, 1); return 0; }
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  // Not for every texture of a burst: bury asks the executor, which takes its lock and looks through its queues. end_unused asks as well.
  if (g->dead) { const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); if (now - g->buried > 4000000u) { g->buried = now; bury(g); } }
  uint32_t h = 0, at = xnTmFind(g->tm, va, key, &h);
  if (at) {
    TmRec *r = rec_get(g, at);
    r->refs++;
    r->ended = 0;
    *id = at; *tex = r->handle; *stencil = r->stencil;
    xnLockDrop(&g->mu, XN_LK_TMGAME);
    home(g, at, UINT32_MAX, "a texture found again");
    ADD(shared, 1);
    return 1;
  }
  char why[96] = {0};
  XnTmTex *l = xnTmTexMake(d, why);
  TmRec *r = calloc(1, sizeof *r);
  int whole = 0;
  if (!l || !r) goto no;
  if (g->by_level && !stencil_metal && (h = execTextureLazyByLevel(g->exec, t))) r->by_level = 1;
  r->as = *t;
  if (!h && !stencil_metal) {
    h = execTextureLazy(g->exec, t);
    if (h && g->places) execTexturePlace(h);
  }
  if (!h) { h = execTexture(g->exec, t); whole = 1; }
  if (!h) goto no;
  if (stencil_metal) {
    ExecTextureDesc s = *t;
    s.format = stencil_metal;
    if (!(r->stencil = execTexture(g->exec, &s))) goto no;
  }
  {
    const uint32_t n = xnTmTexMips(l, NULL, 0);
    XnTmMip *mips = malloc((n ? n : 1) * sizeof *mips);
    if (!mips) goto no;
    xnTmTexMips(l, mips, n);
    int made = 0; uint32_t old = 0;
    r->layout = l; r->va = va; r->bytes = xnTmTexBytes(l); r->handle = h; r->refs = 1;
    r->id = xnTmAdd(g->tm, va, r->bytes, key, mips, n, h, &made, &old);
    if (g->levels && r->id && made) watch_levels(g, r->id, t, mips, n);
    free(mips);
    _Atomic(TmRec *) *slot = r->id ? rec_at(g, r->id, 1) : NULL;
    if (slot && g->finest_by) atomic_store_explicit(&g->finest_by[r->id & 0x1ffffffu], 0, memory_order_relaxed);
    if (!slot) { if (r->id) xnTmRemove(g->tm, r->id); goto no; }
    atomic_store_explicit(slot, r, memory_order_release);
    if (g->stores) xnTmLateMade(g->stores, h, r->id, va, r->bytes);
    r->next = g->by_handle[hash(h)];
    g->by_handle[hash(h)] = r;
    list_empty(g, r);
  }
  if (whole) xnTmKeepWhole(g->tm, r->id);
  if (r->by_level) { xnTmByLevel(g->tm, r->id); execTextureId(h, r->id); }
  *id = r->id; *tex = h; *stencil = r->stencil;
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  if (levels_on()) ADD(home_made, 1);   // nothing shows it yet: its first view, or the first command that uses it, asks for its levels
  else home(g, *id, UINT32_MAX, "a new texture");
  ADD(taken, 1);
  return 1;
no:
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  if (h) execReleaseAfterQueued(g->exec, h);
  if (r && r->stencil) execReleaseAfterQueued(g->exec, r->stencil);
  xnTmTexFree(l);
  free(r);
  if (ADD(refused, 1) < 16) fprintf(stderr, "[TEXMEM] left to the old path: va=%llx dxgi=%u %ux%u %s\n", (unsigned long long)va, d->format, d->width, d->height, why);
  return 0;
}

static void op_give(XnTmGame *g, uint32_t id) {
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  TmRec *r = rec_get(g, id);
  if (!r || --r->refs) { xnLockDrop(&g->mu, XN_LK_TMGAME); return; }
  TmRec **pp = &g->by_handle[hash(r->handle)];
  while (*pp != r) pp = &(*pp)->next;
  *pp = r->next;
  xnTmRemove(g->tm, id);
  if (g->stores) xnTmLateEnded(g->stores, r->handle);
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  xnTmSettle(g->tm);   // what other threads planned for it is queued now, so the release below comes after it
  execReleaseAfterQueued(g->exec, r->handle);
  if (r->stencil) execReleaseAfterQueued(g->exec, r->stencil);
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  r->stamp = execArrivalEpoch(g->exec);
  r->next = g->dead;
  g->dead = r;
  xnLockDrop(&g->mu, XN_LK_TMGAME);
}

// descriptors
static void op_row(XnTmGame *g, uint32_t row, uint32_t gen, uint32_t id) {
  if (row >= g->nrows) return;
  if (g->by_level) {
    const TmRec *r = id ? rec_get(g, id) : NULL;   // the caller's resource keeps it
    atomic_store_explicit(&g->row_tex[row], r && r->by_level ? r->handle : 0, memory_order_relaxed);
  }
  if (g->prev_rows) {
    const uint64_t was = atomic_load_explicit(&g->rows[row], memory_order_relaxed);
    if (was >> 32 != gen) atomic_store_explicit(&g->prev_rows[row], was, memory_order_relaxed);
  }
  atomic_store_explicit(&g->rows[row], (uint64_t)gen << 32 | id, memory_order_release);
}
uint32_t xnTmGameRow(XnTmGame *g, uint32_t row, uint32_t gen) {
  if (!row || row >= g->nrows) return 0;
  const uint64_t v = atomic_load_explicit(&g->rows[row], memory_order_acquire);
  return v >> 32 == gen ? (uint32_t)v : 0;
}
static uint32_t word_mips(uint32_t w3) {
  const uint32_t lo = w3 >> 12 & 15, hi = w3 >> 16 & 15;
  return hi >= lo ? (2u << hi) - (1u << lo) : 0xffffu;
}
// The test g_view makes (src/gpuc/compile/images.metal).
static uint32_t word_id(XnTmGame *g, const uint32_t *w) {
  return w[0] == XN_DESC_IMAGE_W0 && w[6] == ~w[4] ? xnTmGameRow(g, w[4] & 0xffffffu, w[5]) : 0;
}
// XN_TM_WORDS_.., or -1: a buffer, a null descriptor, or one that fits. *lost: the texture it named.
static int words_kind(XnTmGame *g, const uint32_t *w, uint32_t *lost) {
  *lost = 0;
  if (w[0] != XN_DESC_IMAGE_W0) return w[3] >> 31 ? XN_TM_WORDS_FOREIGN : -1;
  if (!w[4] && !w[5]) return -1;
  const uint32_t row = w[4] & 0xffffffu;
  if (w[6] != ~w[4] || !row || row >= g->nrows || !w[5]) return XN_TM_WORDS_DAMAGED;
  if (atomic_load_explicit(&g->rows[row], memory_order_acquire) >> 32 == w[5]) return -1;
  const uint64_t was = atomic_load_explicit(&g->prev_rows[row], memory_order_relaxed);
  if (was >> 32 != w[5] || !(uint32_t)was) return XN_TM_WORDS_STALE;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  const TmRec *r = rec_get(g, (uint32_t)was);
  if (r && r->refs) *lost = r->id;
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  return *lost ? XN_TM_WORDS_LOST : XN_TM_WORDS_STALE;
}
// va: where it lies; 0 = it is being written.
static void words_tell(XnTmGame *g, const uint32_t *w, int kind, uint32_t lost, uint64_t va) {
  static const char *const what[] = {"not written by gfx: the console's own image words, or leftovers", "written by gfx, its check words are wrong",
                                     "its view row was given to another view, and the texture still lives"};
  if (kind == XN_TM_WORDS_STALE) return;
  const uint64_t key = kind == XN_TM_WORDS_FOREIGN ? (uint64_t)w[1] << 32 | w[0] : (uint64_t)w[5] << 32 | w[4];
  for (uint32_t i = 0; i < WORDS_TOLD; i++) {
    uint64_t was = 0;
    if (!atomic_compare_exchange_strong_explicit(&g->words_told[kind][i], &was, key ? key : 1, memory_order_relaxed, memory_order_relaxed)) {
      if (was == key) return;
      continue;
    }
    char t[160];
    // The console's words: address / 256, format, width and height less one, first and last level. gfx fills in all but the address.
    const uint32_t width = (w[1] >> 30 | (w[2] & 0xfffu) << 2) + 1, height = (w[2] >> 14 & 0x3fffu) + 1;
    int n = 0;
    if (kind == XN_TM_WORDS_FOREIGN) n = snprintf(t, sizeof t, "va=%llx ", (unsigned long long)((uint64_t)(w[1] & 0xffu) << 40 | (uint64_t)w[0] << 8));
    snprintf(t + n, sizeof t - (size_t)n, "size=%ux%u hw_format=%u type=%u", width, height, w[1] >> 20 & 0x1ffu, w[3] >> 28);
    if (lost) {
      xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
      const TmRec *r = rec_get(g, lost);
      if (r) snprintf(t, sizeof t, "va=%llx size=%ux%u format=%u texture=%u", (unsigned long long)r->va, r->as.width, r->as.height, xnTmTexFormat(r->layout), r->id);
      xnLockDrop(&g->mu, XN_LK_TMGAME);
    }
    fprintf(stderr, "[ALARM] descriptor_words MEM-26 f3d=%llu %s levels=%u..%u, descriptor %s%llx row=%u gen=%u: %s\n", (unsigned long long)xnProf3dFrame(), t, w[3] >> 12 & 15, w[3] >> 16 & 15,
            va ? "at=" : "written now, ", (unsigned long long)va, w[4] & 0xffffffu, w[5], what[kind]);
    return;
  }
}
static void words_written(XnTmGame *g, const uint32_t *w) {
  uint32_t lost;
  const int k = words_kind(g, w, &lost);
  if (k < 0) return;
  ADD(written[k], 1);
  words_tell(g, w, k, lost, 0);
}
static void scan_odd(void *ctx, uint64_t va, const uint32_t w[8]) {
  XnTmGame *g = ctx;
  uint32_t lost;
  if (!w) { memset(g->scanning, 0, sizeof g->scanning); return; }   // a scan begins; the last one may have been given up
  const int k = words_kind(g, w, &lost);
  if (k < 0) return;
  g->scanning[k]++;
  words_tell(g, w, k, lost, va);
}
int xnTmGameWords(XnTmGame *g, const char *tag, char *out, uint32_t cap) {
  static const char *const name[XN_TM_WORDS] = {"foreign", "damaged", "lost", "stale"};
  if (!g || !g->prev_rows) return 0;
  uint64_t alarm = 0, v[XN_TM_WORDS][2];
  for (uint32_t k = 0; k < XN_TM_WORDS; k++) {
    v[k][0] = atomic_load_explicit(&g->written[k], memory_order_relaxed); v[k][1] = atomic_load_explicit(&g->lying[k], memory_order_relaxed);
    if (k != XN_TM_WORDS_STALE) alarm += v[k][0] + v[k][1];
  }
  uint32_t n = (uint32_t)snprintf(out, cap, "%s f3d=%llu MEM-26=%llu looked=%llu; written+lying:", tag, (unsigned long long)xnProf3dFrame(), (unsigned long long)alarm,
                                  (unsigned long long)atomic_load_explicit(&g->words_looked, memory_order_relaxed));
  for (uint32_t k = 0; k < XN_TM_WORDS && n < cap; k++) n += (uint32_t)snprintf(out + n, cap - n, " %s=%llu+%llu", name[k], (unsigned long long)v[k][0], (unsigned long long)v[k][1]);
  return (int)n;
}
static void finest_by(XnTmGame *g, uint32_t id, uint32_t who) {
  if (!g->finest_by) return;
  _Atomic uint8_t *p = &g->finest_by[id & 0x1ffffffu];
  uint8_t was = atomic_load_explicit(p, memory_order_relaxed);
  if (!was && atomic_compare_exchange_strong(p, &was, (uint8_t)(who + 1u))) { ADD(finest[who], 1); return; }
  if (was == XN_TM_FIRST_UNSEEN + 1 && who == XN_TM_FIRST_SEEN && atomic_compare_exchange_strong(p, &was, 16 | (XN_TM_FIRST_UNSEEN + 1))) ADD(finest_seen_later, 1);
}
static int op_name(XnTmGame *g, const uint32_t *w, uint32_t n) {
  int stale = 0;
  const uint32_t who = n & XN_TM_NAME_UNSEEN ? XN_TM_FIRST_UNSEEN : XN_TM_FIRST_SEEN;
  n &= ~XN_TM_NAME_UNSEEN;
  if (__builtin_expect(g->prev_rows != NULL, 0)) ADD(words_looked, n);
  for (uint32_t i = 0; i < n; i++, w += 8) {
    const uint32_t id = word_id(g, w);
    if (!id) {
      if (__builtin_expect(g->prev_rows != NULL, 0)) words_written(g, w);
      continue;
    }
    const uint32_t mips = word_mips(w[3]);
    stale |= xnTmName(g->tm, id, mips);
    const uint32_t tex = g->by_level ? atomic_load_explicit(&g->row_tex[w[4] & 0xffffffu], memory_order_relaxed) : 0;
    if (tex && mips & 1) finest_by(g, id, who);
    if (tex) execTextureFirst(g->exec, tex, (uint32_t)__builtin_ctz(mips), 0);   // behind xnTmName, see fewer_levels
  }
  return stale;
}
static void report_held(XnTmGame *g);
static void note_ns(_Atomic uint64_t *sum, _Atomic uint64_t *max, uint64_t ns) {
  atomic_fetch_add_explicit(sum, ns, memory_order_relaxed);
  uint64_t m = atomic_load_explicit(max, memory_order_relaxed);
  while (ns > m && !atomic_compare_exchange_weak_explicit(max, &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
}
// execute holds submit_mu then queue_mu, and gfxLock only for the copy side. Nobody takes those locks or
// g->mu inside copy_mu. The core drops turn and state before send takes the executor lock. put_ex only links
// work, even when the executor has filled its flight slots. home and waits for publication stay outside.
static void sync_textures(XnTmGame *g, User *u, uint32_t id) {
  const uint64_t before = atomic_load_explicit(&g->writebacks, memory_order_relaxed);
  if (pthread_rwlock_tryrdlock(&g->copy_mu)) {
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ADD(sync_waits, 1);
    pthread_rwlock_rdlock(&g->copy_mu);
    note_ns(&g->sync_wait_ns, &g->sync_wait_max, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
    // Count only copies with a write-back made while we waited, even across several pieces.
    if (atomic_load_explicit(&g->writebacks, memory_order_relaxed) != before) {
      ADD(copy_waits, 1);
      u->first_copy = before + 1;
    }
  }
  if (u->kind == U_ONE) xnTmSyncOne(g->tm, id, u);
  else {
    if (u->kind != U_EARLY) report_held(g);
    xnTmSync(g->tm, u->kind == U_EARLY ? XN_TM_EARLY : XN_TM_SUBMIT, UINT64_MAX, u);
  }
  if (u->copy_hit) ADD(copy_hits, 1);
  pthread_rwlock_unlock(&g->copy_mu);
}
static void op_sync_words(XnTmGame *g, const uint32_t *w, uint32_t n) {
  uint32_t last = 0;
  atomic_fetch_add_explicit(&g->readers, 1, memory_order_seq_cst);   // gfxLock is given up and nothing here holds a reference: the game may release the texture now
  for (uint32_t i = 0; i < n; i++, w += 8) {
    const uint32_t id = word_id(g, w);
    if (!id || id == last) continue;
    if (home_with_cpu(g, id)) home(g, id, word_mips(w[3]), "a descriptor");
    sync_textures(g, &(User){.kind = U_ONE}, last = id);
  }
  atomic_fetch_sub_explicit(&g->readers, 1, memory_order_release);
}

// the scans, on the worker of xn_tm_free.c
static void scan_resolve(void *ctx, const XnTmFreeDesc *d, uint32_t n, uint32_t *id, uint32_t *mips) {
  XnTmGame *g = ctx;
  for (uint32_t i = 0; i < n; i++) {
    id[i] = xnTmGameRow(g, d[i].row, d[i].gen);
    mips[i] = word_mips(d[i].w3);
    if (!id[i]) {
      if (g->prev_rows) scan_odd(g, d[i].va, (const uint32_t[8]){XN_DESC_IMAGE_W0, 0, 0, d[i].w3, d[i].row, d[i].gen, ~d[i].row, 0});
      continue;
    }
    _Atomic(TmRec *) *p = rec_at(g, id[i], 0);
    if (p && atomic_load_explicit(p, memory_order_acquire) == GONE) { ADD(ended_use, 1); id[i] = 0; }
  }
}
// Ends the records that nothing uses (xn_tm_game.h). gfxLock is held over the two questions: a thread that makes a view of a
// cached texture pins it first and names it under gfxLock before it lets go, so one of them sees it.
static void end_unused(XnTmGame *g) {
  struct XnRa *ra = g->dev->ra;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  bury(g);
  const uint32_t n = g->nempty;
  g->look = grow(g->look, &g->cap_look, n, sizeof *g->look);
  if (n) memcpy(g->look, g->empty, n * sizeof *g->look);
  g->nempty = 0;
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  uint32_t left = 0;
  for (uint32_t at = 0; at < n; at += LOOK) {
    uint64_t cached[LOOK][SAME];
    uint32_t nc[LOOK] = {0}, used[LOOK] = {0};
    const uint32_t m = n - at < LOOK ? n - at : LOOK;
    gfxLock(g->dev);
    for (uint32_t i = 0; i < m; i++) {
      Empty *e = &g->look[at + i];
      if (xnTmUnused(g->tm, e->id)) nc[i] = xn_ra_placed_end(ra, XN_RA_TAG_TEXMEM | e->id, &e->consumer, cached[i], SAME);
      else { used[i] = 1; e->consumer = 0; }
    }
    gfxUnlock(g->dev);
    xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
    for (uint32_t i = 0; i < m; i++) {
      const Empty e = g->look[at + i];
      TmRec *r = rec_get(g, e.id);
      if (!r || !r->refs) continue;   // the game ended it
      if (nc[i]) { r->ended = 1; ADD(ended, 1); }
      if (used[i]) {
        r->ended = 0;
        // With storage again: h_release, on this same thread, lists it the next time.
        if (atomic_load_explicit(&r->filled, memory_order_acquire)) { r->listed = 0; continue; }
      }
      g->empty = grow(g->empty, &g->cap_empty, g->nempty + 1, sizeof *g->empty);
      g->empty[g->nempty++] = e;
      left += !nc[i];
    }
    xnLockDrop(&g->mu, XN_LK_TMGAME);
    for (uint32_t i = 0; i < m; i++)
      for (uint32_t k = 0; k < nc[i]; k++) { ID3D12Resource *res = (ID3D12Resource *)(uintptr_t)cached[i][k]; res->v->Release(res); }
  }
  atomic_store_explicit(&g->waiting, left, memory_order_relaxed);
}
// Why a by_level texture holds what it holds: `dense` bytes, split over the levels it has.
static void held_why(XnTmGame *g, const TmRec *r, uint64_t dense, uint64_t *why) {
  const ExecTextureDesc *t = &r->as;
  uint32_t start = 0;
  const uint32_t held = execTextureHeld(r->handle), need = xnTmFirstMip(g->tm, r->id, 0), named = xnTmFirstMip(g->tm, r->id, 1);
  if (held >= t->levels) return;
  uint64_t all = 0;
  if (need < t->levels) start = xnLevelsStart(t->width, t->height, t->levels, need);
  for (uint32_t k = held; k < t->levels; k++) {
    const uint32_t w = t->width >> k, h = t->height >> k;
    const uint64_t b = xnBcBytes(t->format, w ? w : 1, h ? h : 1, 1, 1) * (t->slices ? t->slices : 1);
    why[named >= t->levels ? XN_TM_HELD_UNNAMED : k >= named ? XN_TM_HELD_NAMED : k >= need ? XN_TM_HELD_WAITING : k >= start ? XN_TM_HELD_FLOOR : XN_TM_HELD_LATE] += b;
    all += b;
  }
  why[XN_TM_HELD_PADDING] += dense > all ? dense - all : 0;
}
// set TM_COUNT_EVERY n (XNATIVE_TM_COUNT_EVERY): the storage behind all copies is counted after every n-th scan.
// Other than 1 also leaves the guest sizes of live and dead copies out of xnTmStatsGet (xnTmStatsCheap), which the lines print as 0.
// 0: never. The figures it leaves out are those of the [TEXMEM] and [TM_WAY4] lines, which then show an older count (at_f3d says which).
uint32_t g_xn_tm_count_every = 1;
static void count_storage(XnTmGame *g) {
  uint64_t by_level[2] = {0}, why[XN_TM_HELD_KINDS] = {0}, sum[2] = {0}, count[XN_TM_DEAD_KINDS] = {0}, bytes[XN_TM_DEAD_KINDS] = {0}, tiny[2] = {0};
  uint32_t n = xnTmAll(g->tm, NULL, NULL, 0) + 4096;
  g->all = grow(g->all, &g->cap_all, n, sizeof *g->all);
  g->named = grow(g->named, &g->cap_named, n, sizeof *g->named);
  const uint32_t have = xnTmAll(g->tm, g->all, g->named, n);
  if (have < n) n = have;
  for (uint32_t at = 0; at < n; at += 512) {   // few at a time: the device's lock is held over each
    const uint32_t k = n - at < 512 ? n - at : 512;
    uint64_t dense[512], dense2[512];
    uint32_t stencil[512]; uint8_t kind[512];
    execTexturePhysBytes(g->exec, g->all + at, k, dense);
    xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
    for (uint32_t i = 0; i < k; i++) {
      const TmRec *r = g->by_handle[hash(g->all[at + i])];
      while (r && r->handle != g->all[at + i]) r = r->next;
      stencil[i] = r ? r->stencil : 0;
      if (r && r->by_level && dense[i]) { by_level[0]++; by_level[1] += dense[i]; held_why(g, r, dense[i], why); }
      TexFormat tf;
      kind[i] = !r ? XN_TM_DEAD_OTHER : r->stencil ? XN_TM_DEAD_STENCIL
              : texFormat(xnTmTexFormat(r->layout), &tf, NULL) != TEX_OK ? XN_TM_DEAD_OTHER : tf.block_w == 1 ? XN_TM_DEAD_UNCOMPRESSED
              : r->bytes < 128u * 1024u ? XN_TM_DEAD_SMALL : XN_TM_DEAD_OTHER;
    }
    xnLockDrop(&g->mu, XN_LK_TMGAME);
    execTexturePhysBytes(g->exec, stencil, k, dense2);
    for (uint32_t i = 0; i < k; i++) {
      const uint64_t b = dense[i] + dense2[i];
      sum[g->named[at + i] != 0] += b;
      if (!g->named[at + i] && b) { count[kind[i]]++; bytes[kind[i]] += b; }
      if (!g->named[at + i] && b && b < 16384 && kind[i] == XN_TM_DEAD_SMALL) { tiny[0]++; tiny[1] += b; }
    }
  }
  for (uint32_t i = 0; i < XN_TM_HELD_KINDS; i++) atomic_store_explicit(&g->by_level_why[i], why[i], memory_order_relaxed);
  atomic_store_explicit(&g->by_level_count, by_level[0], memory_order_relaxed);
  atomic_store_explicit(&g->by_level_bytes, by_level[1], memory_order_relaxed);
  atomic_store_explicit(&g->real_dead, sum[0], memory_order_relaxed);
  for (uint32_t i = 0; i < XN_TM_DEAD_KINDS; i++) {
    atomic_store_explicit(&g->dead_count[i], count[i], memory_order_relaxed);
    atomic_store_explicit(&g->dead_bytes[i], bytes[i], memory_order_relaxed);
  }
  atomic_store_explicit(&g->tiny_count, tiny[0], memory_order_relaxed);
  atomic_store_explicit(&g->tiny_bytes, tiny[1], memory_order_relaxed);
  atomic_store_explicit(&g->real_live, sum[1], memory_order_relaxed);
  atomic_store_explicit(&g->real_f3d, xnProf3dFrame(), memory_order_relaxed);
}
static void scan_after(void *ctx) {
  XnTmGame *g = ctx;
  if (g->places) execPlacesLook(g->exec);
  // The first 64 textures that a descriptor names and that have shown old content for more than one frame: drawn over through an older
  // alias, and no barrier, copy, new descriptor or present has said so since.
  uint32_t id[16], same[16];
  const uint32_t n = g->levels && g->left_said < 64 ? xnTmLeftLonger(g->tm, id, same, 16) : 0;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  for (uint32_t i = 0; i < n; i++) {
    const TmRec *r = rec_get(g, id[i]);
    if (!r) continue;
    g->left_said++;
    // The surfaces over its bytes, the first three. Some may have ended or never been drawn.
    char over[160] = "";
    uint32_t at = 0, found = 0;
    for (uint32_t k = 0, top = atomic_load_explicit(&g->surf_top, memory_order_acquire); k < top; k++) {
      const uint64_t bytes = atomic_load_explicit(&g->surf[k].bytes, memory_order_acquire), va = atomic_load_explicit(&g->surf[k].va, memory_order_acquire);
      if (!va || va >= r->va + r->bytes || r->va >= va + bytes || found++ >= 3) continue;
      at += (uint32_t)snprintf(over + at, sizeof over - at, " %llx+%llx", (unsigned long long)va, (unsigned long long)bytes);
    }
    fprintf(stderr, "[TEXMEM] behind a surface for more than one frame, no barrier, at f3d=%llu: texture %llx+%llx dxgi=%u%s, mips from %u named; %u surfaces over it:%s\n",
            (unsigned long long)xnProf3dFrame(), (unsigned long long)r->va, (unsigned long long)r->bytes, xnTmTexFormat(r->layout),
            same[i] ? ", a surface of the same description" : "", xnTmFirstMip(g->tm, r->id, 1), found, over);
  }
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  for (uint32_t k = 0; k < XN_TM_WORDS; k++) atomic_store_explicit(&g->lying[k], g->scanning[k], memory_order_relaxed);
  end_unused(g);
  // Count storage only for reports because the scan takes locks needed for texture creation and encoding.
  const uint32_t every = __atomic_load_n(&g_xn_tm_count_every, __ATOMIC_RELAXED);
  static uint32_t scans;   // the scan worker's own
  xnTmStatsCheap(every != 1);   // the same switch: xnTmStatsGet's walk over all records, for two figures of the same lines
  if (every && scans++ % every == 0) count_storage(g);
}
static void op_device(XnTmGame *g, struct GfxDevice *d) {
  pthread_mutex_lock(&g->free_mu);
  if (g->dev) fprintf(stderr, "[RED] texmem: a second device; its heaps are not scanned\n");
  else {
    g->dev = d;
    if (!(g->free = xnTmFreeStartGame(d, g->tm, scan_resolve, scan_after, g->prev_rows ? scan_odd : NULL, g))) fprintf(stderr, "[RED] texmem: no thread for the scans\n");
  }
  pthread_mutex_unlock(&g->free_mu);
}
// XNATIVE_MEMGATE=2: stores behind a conversion that nobody reported (xn_tm_late.h)
static XnTmLate *g_late;   // for the executor's notes
static void late_store(const uint64_t (*phys)[2], uint32_t n, uint32_t flags, uint32_t shader) { xnTmLateStore(g_late, phys, n, flags, shader); }
static void late_convert(const void *jobs, uint32_t n) { xnTmLateConverted(g_late, jobs, n); }
static uint32_t l_page_at(void *c, uint64_t va) { return xnTmGuardPageAt(((XnTmGame *)c)->mem, va); }
static uint64_t l_queued(void *c) { return execArrivalEpoch(((XnTmGame *)c)->exec); }
static uint64_t l_executed(void *c) { return execExecutedArrival(((XnTmGame *)c)->exec); }
static void l_about(void *c, uint32_t id, uint64_t at, char *out, uint32_t cap) {
  XnTmGame *g = c;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  const TmRec *r = rec_get(g, id);
  if (r) {
    XnTmMip m[64];
    const uint32_t n = xnTmTexMips(r->layout, m, 64);
    int level = -1;   // the first one with bytes in this 16 KiB part
    for (uint32_t i = 0; i < n && i < 64 && level < 0; i++) if (r->va + m[i].at < (at | 16383) + 1 && r->va + m[i].at + m[i].bytes > at) level = (int)m[i].mip;
    snprintf(out, cap, "texture=%u va=%llx size=%ux%u format=%u level=%d", id, (unsigned long long)r->va, r->as.width, r->as.height, xnTmTexFormat(r->layout), level);
  }
  xnLockDrop(&g->mu, XN_LK_TMGAME);
}
int xnTmGameLate(XnTmGame *g, uint64_t f3d, char *out, uint32_t cap) { return g && g->stores ? xnTmLateLine(g->stores, f3d, out, cap) : 0; }
static void say_left(XnTmGame *g, const XnTmLeftEnded *l, const char *how, int gone) {   // gone: its format, too
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  const TmRec *r = gone ? NULL : rec_get(g, l->id);
  const uint32_t dxgi = r ? xnTmTexFormat(r->layout) : 0;
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  fprintf(stderr, "[TEXMEM] was behind a surface for %llu presents, up to f3d=%llu: texture %llx+%llx dxgi=%u, %s\n", (unsigned long long)l->frames,
          (unsigned long long)xnProf3dFrame(), (unsigned long long)l->va, (unsigned long long)l->bytes, dxgi, how);
}
void xnTmGameLeftsOpen(XnTmGame *g) {
  if (!g || !g->levels) return;
  static XnTmLeftEnded l[256];   // once a run
  for (uint32_t i = 0, n = xnTmLeftsOpen(g->tm, l, 256); i < n; i++) say_left(g, &l[i], "still behind at the exit", 0);
}
static void say_late(XnTmGame *g) {
  for (uint32_t i = 0; i < 8; i++) {
    const uint32_t set = atomic_exchange_explicit(&g->late_who[i].set, 0, memory_order_acquire);
    if (!set) continue;
    xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
    const TmRec *r = rec_get(g, g->late_who[i].id);
    const uint64_t va = r ? r->va : 0, bytes = r ? r->bytes : 0;
    const uint32_t dxgi = r ? xnTmTexFormat(r->layout) : 0;
    xnLockDrop(&g->mu, XN_LK_TMGAME);
    fprintf(stderr, "[TEXMEM] a late report behind the bytes that came home, before the conversion, near f3d=%llu: texture %llx+%llx dxgi=%u, %s\n", (unsigned long long)xnProf3dFrame(),
            (unsigned long long)va, (unsigned long long)bytes, dxgi, set == 2 ? "the surface claims again" : "no news");
  }
}
void xnTmGamePresent(XnTmGame *g) {
  if (!g) return;
  if (g->levels && atomic_load_explicit(&g->late_n, memory_order_relaxed)) say_late(g);
  if (g->stores) xnTmLateFrame(g->stores, xnProf3dFrame());
  if (g->levels) {
    static const char *const how[] = {"planned again", "no longer named", "removed"};
    XnTmRowEnded e[32];
    xnTmFrame(g->tm, xnProf3dFrame());
    for (uint32_t i = 0, n = xnTmRowsEnded(g->tm, e, 32); i < n; i++)
      fprintf(stderr, "[TEXMEM] named without what was left out for %llu 3D frames up to f3d=%llu: texture %u %llx+%llx, %s, %s\n", (unsigned long long)e[i].frames,
              (unsigned long long)xnProf3dFrame(), e[i].handle, (unsigned long long)e[i].va, (unsigned long long)e[i].bytes, e[i].never ? "never filled" : "filled before", how[e[i].how]);
    XnTmLeftEnded l[64];
    for (uint32_t n = 64; n == 64;) {
      n = xnTmLeftsEnded(g->tm, l, 64);
      for (uint32_t i = 0; i < n; i++) say_left(g, &l[i], how[l[i].how], l[i].how == 2);
    }
  }
  pthread_mutex_lock(&g->free_mu);
  xnTmFreePresent(g->free);
  pthread_mutex_unlock(&g->free_mu);
}
int xnTmGameScans(XnTmGame *g, XnTmFreeStats *out) {
  pthread_mutex_lock(&g->free_mu);
  const int on = g->free != NULL;
  if (on) xnTmFreeStatsGet(g->free, out);
  pthread_mutex_unlock(&g->free_mu);
  return on;
}
void xnTmGameQuit(XnTmGame *g) {
  if (!g) return;
  pthread_mutex_lock(&g->free_mu);
  if (!g->quitting) {
    g->quitting = 1;
    if (g->free) { xnTmFreeReport(g->free, "stop"); xnTmFreeQuit(g->free); }
    const uint32_t mode = __atomic_load_n(&g_xn_home_async, __ATOMIC_RELAXED);
    uint64_t n[TEX_HOME_REASONS], total = 0;
    for (int i = 0; i < TEX_HOME_REASONS; i++) total += n[i] = atomic_load(&g->view_home[i]);
    if (mode || total)
      fprintf(stderr, "[HOME_ASYNC] queued %llu ranges without waiting, joined %llu, checked %llu, kept the old way for busy %llu shared %llu merge %llu mapping %llu other %llu\n",
              (unsigned long long)n[TEX_HOME_OK], (unsigned long long)n[TEX_HOME_JOINED], (unsigned long long)n[TEX_HOME_CHECKED],
              (unsigned long long)n[TEX_HOME_BUSY], (unsigned long long)n[TEX_HOME_SHARED], (unsigned long long)n[TEX_HOME_MERGE],
              (unsigned long long)n[TEX_HOME_MAP], (unsigned long long)n[TEX_HOME_OTHER]);
    if (mode == 2 || atomic_load(&g->compared) || atomic_load(&g->skipped))
      fprintf(stderr, "[HOME_ASYNC] compared %llu parts, differing %llu, skipped %llu\n",
              (unsigned long long)atomic_load(&g->compared), (unsigned long long)atomic_load(&g->differing), (unsigned long long)atomic_load(&g->skipped));
  }
  pthread_mutex_unlock(&g->free_mu);
}
void xnTmGameStop(XnTmGame *g) {
  if (!g) return;
  xnTmGameQuit(g);
  pthread_mutex_lock(&g->free_mu);
  XnTmFree *f = g->free;
  g->free = NULL;
  pthread_mutex_unlock(&g->free_mu);
  xnTmFreeStop(f);
}

// submits
static void op_hold(XnTmGame *g, const uint32_t *ids, uint32_t n) {
  const uint64_t t0 = cost_t0();
  for (uint32_t i = 0; g->finest_by && i < n; i++) {
    const uint32_t mips = xnTmUseMips(ids[i]);
    const TmRec *r = mips & 1 ? rec_get(g, XN_TM_USE_ID(ids[i])) : NULL;
    if (r && r->by_level) finest_by(g, r->id, mips == 1 ? XN_TM_FIRST_LEVEL : XN_TM_FIRST_ALL);
  }
  for (uint32_t i = 0; i < n; i++) { home(g, XN_TM_USE_ID(ids[i]), xnTmUseMips(ids[i]), "a command"); (void)xnTmHold(g->tm, XN_TM_USE_ID(ids[i]), xnTmUseMips(ids[i])); }
  cost_end(XN_COST_HOLD, t0);
}
static void op_let_go(XnTmGame *g, const uint32_t *ids, uint32_t n) { for (uint32_t i = 0; i < n; i++) xnTmLetGo(g->tm, XN_TM_USE_ID(ids[i]), xnTmUseMips(ids[i])); }

// Reports again the writes that were queued behind a wait and that the executor has passed since.
static void report_held(XnTmGame *g) {
  if (!atomic_load_explicit(&g->nheld_now, memory_order_acquire)) return;
  const uint64_t t0 = cost_t0(), passed = execExecutedArrival(g->exec);
  pthread_mutex_lock(&g->held_mu);
  uint32_t k = 0;
  for (uint32_t i = 0; i < g->nheld; i++) {
    const HeldWrite w = g->held[i];
    if (w.at > passed) { g->held[k++] = w; continue; }
    xnTmWroteSpan(g->tm, w.va, w.bytes, XN_TM_W_AGAIN, w.at);
    ADD(reported_again, 1);
  }
  g->nheld = k;
  atomic_store_explicit(&g->nheld_now, k, memory_order_release);
  pthread_mutex_unlock(&g->held_mu);
  cost_end(XN_COST_HELD, t0);
}
static void op_sync(XnTmGame *g) {
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  sync_textures(g, &(User){.kind = U_SUBMIT}, 0);
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  ADD(sync_ns, ns);
  if (ns > 10000) xnProfAddTexConv(ns);   // as texSync does
  uint64_t m = atomic_load_explicit(&g->sync_max_ns, memory_order_relaxed);
  while (ns > m && !atomic_compare_exchange_weak_explicit(&g->sync_max_ns, &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
}
_Static_assert((int)XN_TM_Q_ENDED == (int)EXEC_MAINT_QUEUE + 1, "the queue numbers");
static void note_raw(XnTmGame *g, uint64_t va, uint64_t bytes, uint64_t at) {
  for (uint64_t p = va & ~0x3fffull; p < va + bytes; p += 0x4000) {
    const uint32_t pg = xnTmGuardPageAt(g->mem, p);
    if (pg >= MEM_PHYS_PAGES) continue;
    _Atomic uint64_t *w = &g->raw_at[(uint64_t)pg * 4 + (p >> 14 & 3)];
    uint64_t was = atomic_load_explicit(w, memory_order_relaxed);
    while (was < at && !atomic_compare_exchange_weak_explicit(w, &was, at, memory_order_relaxed, memory_order_relaxed)) {}
  }
}
static void count_late(XnTmGame *g, uint64_t va, uint64_t bytes, uint64_t at) {
  // The third newest position of an ended ticket below `at`: what was queued before it is surely older.
  uint64_t low[3] = {0};
  for (uint32_t i = 0; i < 8; i++) {
    uint64_t x = atomic_load_explicit(&g->ended_at[i], memory_order_relaxed);
    if (x >= at || x == low[0] || x == low[1]) continue;
    for (uint32_t k = 0; k < 3; k++) if (x > low[k]) { const uint64_t y = low[k]; low[k] = x; x = y; }
  }
  const uint32_t last = atomic_load_explicit(&g->ended_n, memory_order_relaxed);
  if (atomic_load_explicit(&g->ended_at[last & 7], memory_order_relaxed) != at) {
    atomic_store_explicit(&g->ended_at[(last + 1) & 7], at, memory_order_relaxed);
    atomic_store_explicit(&g->ended_n, last + 1, memory_order_relaxed);
  }
  uint64_t late = 0, maybe = 0;
  for (uint64_t p = va & ~0x3fffull; p < va + bytes; p += 0x4000) {
    const uint32_t pg = xnTmGuardPageAt(g->mem, p);
    if (pg >= MEM_PHYS_PAGES) continue;
    const uint64_t raw = atomic_load_explicit(&g->raw_at[(uint64_t)pg * 4 + (p >> 14 & 3)], memory_order_relaxed);
    if (raw > at) late++; else if (raw > low[2]) maybe++;
  }
  if (late) ADD(late, late);
  if (maybe) ADD(late_maybe, maybe);
}
static void op_wrote(XnTmGame *g, uint32_t q, uint64_t va, uint64_t bytes, uint32_t by, uint64_t at) {
  if (!va || !bytes) return;
  if (by == XN_TM_W_RAW) note_raw(g, va, bytes, at);
  not_loaded(g, va, bytes, by != XN_TM_W_RAW);
  for (uint64_t p = va & ~(MEM_PAGE - 1); p < va + bytes; p += MEM_PAGE) {
    const uint32_t pg = xnTmGuardPageAt(g->mem, p);
    if (pg < MEM_PHYS_PAGES && !raw_page(g, pg)) atomic_fetch_or_explicit(&g->raw[pg >> 6], 1ull << (pg & 63), memory_order_relaxed);
  }
  if (q < EXEC_MAPS_QUEUE && execQueueWaits(g->exec, q)) {
    pthread_mutex_lock(&g->held_mu);
    g->held = grow(g->held, &g->cap_held, g->nheld + 1, sizeof *g->held);
    g->held[g->nheld++] = (HeldWrite){va, bytes, at};
    atomic_store_explicit(&g->nheld_now, g->nheld, memory_order_release);
    pthread_mutex_unlock(&g->held_mu);
    ADD(held_writes, 1);
  }
  xnTmWroteSpan(g->tm, va, bytes, by, at);
}
// What copy command `c` wrote into plane `plane` of r's copy.
static XnTmBox copied_box(const ExecCopy *c, uint32_t handle) {
  XnTmBox b = {.plane = c->plane == 2, .level = c->to_level, .z = c->to_slice, .w = c->size[0], .h = c->size[1], .d = 1};
  uint32_t to = 1, from = 1;   // texels each way of an element
  (void)execFormatBytes(execTextureFormat(handle), c->plane, &to);
  if (c->kind == EXEC_COPY_BLIT || c->kind == EXEC_COPY_SCALE) b.level = b.z = 0, b.w = c->to_origin[0], b.h = c->to_origin[1];   // there the size of the output
  else {
    b.x = c->to_origin[0] / to, b.y = c->to_origin[1] / to;
    if (c->to_origin[2] || c->size[2] > 1) b.z = c->to_origin[2], b.d = c->size[2];   // a volume, which has no slices
  }
  // The size counts texels of the source, and an element is copied to an element.
  if (c->kind != EXEC_COPY_TEXTURE || !execFormatBytes(execTextureFormat(c->from_texture), c->plane, &from)) from = to;
  b.w = (b.w + from - 1) / from, b.h = (b.h + from - 1) / from;
  return b;
}
// The old engine hears of it like of any write by address: a surface there that has the bytes too has to take them again. One that
// was drawn before the copy has given up its claim by now (`over`, op_home); one that was drawn after it keeps it.
static void copied_span(XnTmGame *g, uint32_t q, uint64_t va, uint64_t bytes, uint64_t at) {
  op_wrote(g, q, va, bytes, XN_TM_W_RAW, at);
  // Behind a wait it is told again once it has run: until then a surface may take the bytes of before and count as equal to memory.
  texRawWrote(g->tex, &(TexRawWrite){.va = va, .bytes = bytes, .at = at, .loose = 1}, q < EXEC_MAPS_QUEUE && execQueueWaits(g->exec, q));
}
// Whose copy `c` writes, among the textures `ids`. *at: where the last one was found; the ids are in the order of the copies.
static TmRec *copied_one(XnTmGame *g, const uint32_t *ids, uint32_t n, uint32_t *at, const ExecCopy *c) {
  if (c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL || c->kind == EXEC_COPY_FROM_TEXTURE) return NULL;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t k = (*at + i) % n;
    TmRec *r = rec_get(g, ids[k]);   // the caller's command list keeps the resource, and with it a reference
    if (r && r->handle == c->to_texture) { *at = k; return r; }
  }
  return NULL;
}
// The bytes that `c` wrote into r's texture. Rows whose 16 KiB parts follow each other go together.
static void copied_rows(XnTmGame *g, uint32_t q, const TmRec *r, const ExecCopy *c, uint64_t at, void (*each)(XnTmGame *, uint32_t, uint64_t, uint64_t, uint64_t)) {
  const XnTmBox b = copied_box(c, r->handle);
  uint64_t lo, hi, end = 0, first = 0;
  for (uint32_t z = b.z; z < b.z + b.d; z++)
    for (uint32_t y = 0; xnTmTexBoxRow(r->layout, &b, z, y, &lo, &hi); y++) {
      lo += r->va, hi += r->va;
      if (end && lo >= first && lo / 16384 <= (end - 1) / 16384 + 1) { if (hi > end) end = hi; continue; }
      if (end) each(g, q, first, end - first, at);
      first = lo, end = hi;
    }
  if (end) each(g, q, first, end - first, at);
}
// The old engine's surfaces there take the copied bytes too (texRawUploads): the report comes too late for a draw of the same submit
// and for one behind the same wait.
static _Thread_local struct { GpuConvertJob *v; uint32_t n, cap; } t_up;
static void copied_up(XnTmGame *g, uint32_t q, uint64_t va, uint64_t bytes, uint64_t how) {
  (void)q;
  for (;;) {
    const uint32_t got = texRawUploads(g->tex, va, bytes, (int)how, NULL, 0, t_up.v ? t_up.v + t_up.n : NULL, t_up.cap - t_up.n);
    if (got <= t_up.cap - t_up.n) { t_up.n += got; return; }
    t_up.v = grow(t_up.v, &t_up.cap, t_up.n + got, sizeof *t_up.v);
  }
}
static void op_copied_begin(XnTmGame *g) {
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const int busy = pthread_rwlock_trywrlock(&g->copy_mu);
  if (busy) pthread_rwlock_wrlock(&g->copy_mu);
  g->pair_from = busy ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : t0;
  if (busy) { ADD(begin_waits, 1); note_ns(&g->begin_wait_ns, &g->begin_wait_max, g->pair_from - t0); }
}
static void op_copied_into(XnTmGame *g, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to) {
  // Only the bytes that were copied: other bytes of the texture can have a newer writer (the CPU, DirectStorage) by the time
  // the GPU comes to this.
  uint32_t k = 0, last = 0;
  const uint64_t how = TEX_RAW_LOOSE | (q < EXEC_MAPS_QUEUE && execQueueWaits(g->exec, q) ? TEX_RAW_HELD : 0);
  t_up.n = 0;
  for (uint32_t i = from; i < to; i++) {
    if (s->ops[i].op != EXEC_OP_COPY) continue;
    const ExecCopy *c = &s->copies[s->ops[i].at];
    TmRec *r = copied_one(g, ids, n, &last, c);
    if (!r) continue;
    const XnTmBox b = copied_box(c, r->handle);
    for (;;) {
      uint32_t add;
      const uint32_t need = xnTmTexBoxJobs(r->layout, r->va, r->handle, &b, t_jobs.v ? t_jobs.v + k : NULL, t_jobs.cap - k, &add);
      if (need > t_jobs.cap - k) { t_jobs.v = grow(t_jobs.v, &t_jobs.cap, k + need, sizeof *t_jobs.v); continue; }
      if (add) r->copied_at = atomic_load_explicit(&g->writebacks, memory_order_relaxed) + 1;
      k += add;
      break;
    }
    copied_rows(g, q, r, c, how, copied_up);
    ADD(copied, 1);
  }
  if (k) {
    execConvertAsyncOnQueue(g->exec, q, t_jobs.v, k, NULL, NULL);
    if (t_up.n) { execConvertAsyncOnQueue(g->exec, q, t_up.v, t_up.n, NULL, NULL); ADD(copied_up, t_up.n); }
    ADD(writebacks, 1);
  }
  ADD(pairs, 1);
  note_ns(&g->pair_ns, &g->pair_max, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - g->pair_from);
  pthread_rwlock_unlock(&g->copy_mu);
}
// Report all copies once, after the last write-back. A sync between pieces has seen only the earlier
// pieces, so it must hear about the rest before the next use.
static void op_copied(XnTmGame *g, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint64_t at) {
  uint32_t last = 0;
  for (uint32_t i = 0; i < s->nops; i++) {
    if (s->ops[i].op != EXEC_OP_COPY) continue;
    const ExecCopy *c = &s->copies[s->ops[i].at];
    const TmRec *r = copied_one(g, ids, n, &last, c);
    if (r) copied_rows(g, q, r, c, at, copied_span);
  }
}

// Where to cut ops [from, to) so that the write-back comes directly behind the copies: behind the last one, once an op follows
// that can see or write that memory. A shader does it through a pointer nobody knows here, so every draw and dispatch counts.
static uint32_t op_copied_next(XnTmGame *g, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to) {
  uint64_t lo = UINT64_MAX, hi = 0;   // around the textures copied into so far
  uint32_t last = 0, behind = to;
  for (uint32_t i = from; i < to; i++) {
    const ExecOp o = s->ops[i];
    uint64_t w = 0, wn = 0, r = 0, rn = 0;   // guest memory that the op writes and reads
    switch (o.op) {
    case EXEC_OP_BARRIER: case EXEC_OP_QUERY_ZERO: continue;
    case EXEC_OP_COPY: {
      const ExecCopy *c = &s->copies[o.at];
      const TmRec *t = copied_one(g, ids, n, &last, c);
      if (c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL || c->kind == EXEC_COPY_FROM_TEXTURE) w = c->to_va, wn = c->bytes;
      if (c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_TO_TEXTURE) r = c->from_va, rn = c->bytes;
      if ((wn && w < hi && w + wn > lo) || (rn && r < hi && r + rn > lo)) break;
      if (t) { if (t->va < lo) lo = t->va; if (t->va + t->bytes > hi) hi = t->va + t->bytes; behind = i + 1; }
      continue;
    }
    case EXEC_OP_CLEAR:
      if (s->clears[o.at].texture) continue;
      w = s->clears[o.at].to_va, wn = s->clears[o.at].bytes;
      if (w < hi && w + wn > lo) break;
      continue;
    case EXEC_OP_RESOLVE:
      w = s->resolves[o.at].to_va, wn = (uint64_t)s->resolves[o.at].count * 8;
      if (w < hi && w + wn > lo) break;
      continue;
    default: break;   // draws, dispatches, labels, page edits, acceleration structures
    }
    if (hi) { ADD(splits, 1); return behind; }
  }
  return to;
}

static void op_surface(XnTmGame *g, TexId id, uint64_t va, uint64_t bytes) {
  if (id >= SURFACES) { fprintf(stderr, "[RED] texmem: surface id %u\n", id); return; }
  atomic_store_explicit(&g->surf[id].bytes, 0, memory_order_relaxed);
  atomic_store_explicit(&g->surf[id].frame, 0, memory_order_relaxed);
  uint32_t top = atomic_load_explicit(&g->surf_top, memory_order_relaxed);
  while (id >= top && !atomic_compare_exchange_weak_explicit(&g->surf_top, &top, id + 1, memory_order_release, memory_order_relaxed)) {}
  atomic_store_explicit(&g->surf[id].va, va, memory_order_release);
  atomic_store_explicit(&g->surf[id].bytes, bytes, memory_order_release);
  if (va && bytes) note_drawn(g, va, bytes);   // the old engine takes a new surface for newer than the memory, too
}
static void after_home(XnTmGame *g, uint64_t va, uint64_t bytes, int claims) {
  uint32_t id[8];
  const uint32_t n = xnTmLacking(g->tm, va, bytes, id, 8);
  if (!n) return;
  if (claims) ADD(late_claims, n); else ADD(late_no_news, n);
  for (uint32_t i = 0; i < n && i < 8 && atomic_load_explicit(&g->late_n, memory_order_relaxed) < 8; i++) {
    const uint32_t k = atomic_fetch_add_explicit(&g->late_n, 1, memory_order_relaxed);
    if (k >= 8) return;
    g->late_who[k].id = id[i];
    atomic_store_explicit(&g->late_who[k].set, claims ? 2 : 1, memory_order_release);
  }
}
static void op_no_news(XnTmGame *g, TexId id) {
  if (!g->levels || id >= SURFACES) return;
  const uint64_t bytes = atomic_load_explicit(&g->surf[id].bytes, memory_order_acquire), va = atomic_load_explicit(&g->surf[id].va, memory_order_acquire);
  if (va && bytes) after_home(g, va, bytes, 0);
}
static void op_surface_wrote(XnTmGame *g, uint32_t q, TexId id, uint64_t at) {
  if (id >= SURFACES) return;
  const uint64_t bytes = atomic_load_explicit(&g->surf[id].bytes, memory_order_acquire);
  const uint64_t va = atomic_load_explicit(&g->surf[id].va, memory_order_acquire), when = at ? at : execArrivalEpoch(g->exec);
  if (q == XN_TM_Q_ENDED && va && bytes) { count_late(g, va, bytes, when); if (g->levels) after_home(g, va, bytes, 1); }
  if (va && bytes) {
    atomic_store_explicit(&g->surf[id].frame, xnProf3dFrame(), memory_order_relaxed);
    note_drawn(g, va, bytes);   // the old engine has marked it already
    // Does it say so? Never a yes in a run means that `home` leaves out bytes it should bring.
    static _Atomic uint32_t nth;
    if (!(atomic_fetch_add_explicit(&nth, 1, memory_order_relaxed) & 255)) { ADD(newer_asked, 1); if (texSurfaceNewer(g->tex, va, bytes)) ADD(newer_yes, 1); }
  }
  op_wrote(g, q, va, bytes, XN_TM_W_SURFACE, when);
}
static void op_made(XnTmGame *g, const TexDesc *d, uint64_t va) {
  if (!g->levels) return;
  uint64_t key[4];
  TexDesc ro = *d;
  ro.flags = 0;   // the key is of read-only ones
  const uint32_t id = va && xnTmTexKey(&ro, key) ? xnTmFind(g->tm, va, key, NULL) : 0;
  if (id && xnTmSameSurface(g->tm, id)) ADD(same_surface, 1);
}
static int op_over(XnTmGame *g, TexId id, uint32_t tm) {
  const TmRec *r = rec_get(g, tm);   // the caller's resource keeps it
  if (!r || id >= SURFACES) return 0;
  const uint64_t bytes = atomic_load_explicit(&g->surf[id].bytes, memory_order_acquire), va = atomic_load_explicit(&g->surf[id].va, memory_order_acquire);
  return va && va < r->va + r->bytes && r->va < va + bytes;
}

// Page edits never take copy_mu. Their conversions run inside the edit, at its place in queue order.
// copied_next cuts before a following edit and submit_mu keeps a separate edit out of the pair.
// A fence ordering an edit on another queue also falls outside the pair.
void xnTmGameEditQueued(XnTmGame *g, uint64_t va, const uint32_t *pages, uint32_t n) { xnTmEditQueued(g->tm, va, pages, n); }
uint32_t xnTmGameMapped(XnTmGame *g, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  if (!g->mapped_on) {
    User u = {.kind = U_MAPPED};
    g->mapped.n = g->mapped_at = 0;
    t_edit = 1;
    xnTmMapped(g->tm, va, pages, n, execExecutedArrival(g->exec), &u);
    t_edit = 0;
    g->mapped_on = 1;
  }
  const uint32_t left = g->mapped.n - g->mapped_at, k = left < max ? left : max;
  if (k) memcpy(jobs, g->mapped.v + g->mapped_at, k * sizeof *jobs);
  g->mapped_at += k;
  return left;
}
void xnTmGameMappedDone(XnTmGame *g) { g->mapped_on = g->run_left && --g->run_left; }
void xnTmGameMappedRun(XnTmGame *g, const XnTmEdit *e, uint32_t n) {
  if (!n) return;
  User u = {.kind = U_MAPPED};
  g->mapped.n = g->mapped_at = 0;
  t_edit = 1;
  xnTmMappedRun(g->tm, e, n, execExecutedArrival(g->exec), &u);
  t_edit = 0;
  g->mapped_on = 1;
  g->run_left = n;
}

// DirectStorage
void xnTmGameEarly(XnTmGame *g) {
  sync_textures(g, &(User){.kind = U_EARLY}, 0);
}
void xnTmGameFence(XnTmGame *g, int owned, uint64_t *lo, uint64_t *hi) {
  User u = {.kind = owned ? U_OWNED : U_SUBMIT};
  sync_textures(g, &u, 0);
  if (u.lo) { if (!*lo) *lo = u.lo; *hi = u.hi; }
}

// the live check
uint32_t xnTmGameBackJobs(void *ctx, uint32_t handle, uint64_t lo_va, uint64_t hi_va, GpuConvertJob *out, uint32_t max) {
  XnTmGame *g = ctx;
  uint32_t n = 0;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  for (TmRec *r = g->by_handle[hash(handle)]; r; r = r->next)
    if (r->handle == handle) { n = xnTmTexBackJobs(r->layout, r->va, handle, lo_va, hi_va, out, max); break; }
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  return n;
}
uint8_t xnTmGameFormat(void *ctx, uint32_t handle) {
  XnTmGame *g = ctx;
  uint8_t f = 0;
  xnLockTake(&g->mu, XN_LK_TMGAME, (uintptr_t)__func__);
  for (TmRec *r = g->by_handle[hash(handle)]; r; r = r->next) if (r->handle == handle) { f = (uint8_t)xnTmTexFormat(r->layout); break; }
  xnLockDrop(&g->mu, XN_LK_TMGAME);
  return f;
}

void xnTmGameStatsGet(XnTmGame *g, XnTmGameStats *s) {
#define GET(x) s->x = atomic_load_explicit(&g->x, memory_order_relaxed)
  GET(compared); GET(differing); GET(skipped);
  GET(sync_waits); GET(copy_waits); GET(copy_hits);
  GET(sync_wait_ns); GET(sync_wait_max); GET(begin_waits); GET(begin_wait_ns); GET(begin_wait_max); GET(pairs); GET(pair_ns); GET(pair_max);
  s->home_queued = atomic_load(&g->view_home[TEX_HOME_OK]);
  s->home_joined = atomic_load(&g->view_home[TEX_HOME_JOINED]);
  GET(taken); GET(late_no_news); GET(late_claims); GET(shared); GET(refused); GET(jobs); GET(job_bytes); GET(early); GET(conservative); GET(exports); GET(homes); GET(homed); GET(home_refused); GET(home_unseen); GET(home_spared); GET(home_made); s->home_long = atomic_load_explicit(&g->long_waits, memory_order_relaxed); GET(claims_kept); GET(home_skipped); GET(behind_write); GET(skipped_behind_write); GET(newer_asked); GET(newer_yes); GET(same_surface); GET(barrier_waits); GET(barrier_ns); GET(barrier_max_ns); GET(home_ns); GET(home_max_ns); GET(copied); GET(writebacks); GET(splits); GET(copied_up);
  GET(held_writes); GET(late); GET(late_maybe); GET(reported_again); GET(given_back); GET(kept); GET(freed_bytes); GET(real_live); GET(real_dead); GET(by_level_count); GET(by_level_bytes); GET(real_f3d); GET(tiny_count); GET(tiny_bytes); GET(ended); GET(waiting); GET(ended_use); GET(sync_ns); GET(sync_max_ns);
  GET(by_level_left); GET(left_unnamed); GET(no_page); GET(no_page_parts);
  for (uint32_t i = 0; i < 3; i++) GET(left_edit[i]);
  for (uint32_t i = 0; i < 2 * XN_TM_LEFT_KINDS; i++) GET(left_shows[i / XN_TM_LEFT_KINDS][i % XN_TM_LEFT_KINDS]);
  for (uint32_t i = 0; i < XN_TM_HELD_KINDS; i++) GET(by_level_why[i]);
  for (uint32_t i = 0; i < XN_TM_FIRSTS; i++) GET(finest[i]);
  GET(finest_seen_later);
  for (uint32_t i = 0; i < XN_TM_DEAD_KINDS; i++) { GET(dead_count[i]); GET(dead_bytes[i]); }
#undef GET
}
XnTm *xnTmGameOwner(XnTmGame *g) { return g->tm; }

int xnTmGameShare(XnTmGame *g) {
  g->places = execPlacesStart(g->exec);
  if (g->places && (g->row_tex = calloc(g->nrows, sizeof *g->row_tex))) {
    g->by_level = 1;
    execLevelsDue(g->exec, h_due, g);
    g->finest_by = calloc(1u << 25, 1);   // only the pages of ids that exist are ever touched
  }
  return g->places ? 1 + g->by_level : 0;
}
// On the executor's thread, in every run: the owner has to know. The rest only with XNATIVE_MEMGATE=1: the first 256 textures are named; the owner counts all.
static void left_out(void *ctx, const GpuConvertJob *j) {
  static const char *const says[XN_TM_LEFT_KINDS] = {"the stand-in", "other levels", "what it had", "a level never filled"};
  XnTmGame *g = ctx;
  uint64_t tex[3] = {0, 0, 0};
  const uint32_t what = xnTmLeftOut(g->tm, j->texture, j->va, j->bytes, tex);
  if (!g->levels) return;
  if (execGoneMadeByEdit(g->exec)) ADD(left_edit[!what ? 2 : what & 8 ? 1 : 0], 1);
  execLeftBoundAdd(g->exec, j, tex[0], tex[1]);
  const uint32_t shows = execTextureShows(j->texture, j->level);
  const uint32_t kind = shows < 2 ? shows : what & 8 ? 3 : 2;
  const TmRec *rec = what ? rec_get(g, (uint32_t)tex[2]) : NULL;
  const int by_level = rec && rec->by_level;
  if (what & 2) ADD(left_shows[by_level][kind], 1); else ADD(left_unnamed, 1);
  for (uint32_t i = 0; i < g->nleft; i++) if (g->left_tex[i] == j->texture) return;
  if (g->nleft == sizeof g->left_tex / sizeof *g->left_tex) return;
  g->left_tex[g->nleft++] = j->texture;
  fprintf(stderr, "[TEXMEM] a conversion left out at f3d=%llu, its page is gone: texture %u %llx+%llx metal=%u, level %u, bytes %llx+%llx; %s%s, shows %s%s\n",
          (unsigned long long)xnProf3dFrame(), j->texture, (unsigned long long)tex[0], (unsigned long long)tex[1], execTextureFormat(j->texture), j->level,
          (unsigned long long)j->va, (unsigned long long)j->bytes, !what ? "the texture has ended" : what & 2 ? "named" : "not named", by_level ? ", by level" : "", says[kind],
          what & 4 ? "; [RED] it passes for converted" : "");
}
XnTmGame *xnTmGameCreate(Mem *mem, Tex *tex, Exec *exec, uint32_t view_rows) {
  XnTmGame *g = calloc(1, sizeof *g);
  if (!g) return NULL;
  g->mem = mem; g->tex = tex; g->exec = exec; g->nrows = view_rows;
  g->rows = calloc(view_rows, sizeof *g->rows);
  g->raw = calloc(MEM_PHYS_PAGES / 64, sizeof *g->raw);
  g->surf = calloc(SURFACES, sizeof *g->surf);
  g->loaded = calloc(MEM_PHYS_PAGES, sizeof *g->loaded);   // only what is written takes memory
  g->raw_at = calloc((size_t)MEM_PHYS_PAGES * 4, sizeof *g->raw_at);   // only what is written takes memory
  pthread_mutex_init(&g->mu, NULL);
  static const XnTmLockHooks hooks = {&g_xn_lock_spin, &g_xn_lock_meter, xnLockRustWait, xnLockRustHold};
  xnTmLockHooks(&hooks);
  pthread_mutex_init(&g->held_mu, NULL);
  pthread_mutex_init(&g->home_mu, NULL);
  pthread_cond_init(&g->home_cv, NULL);
  g->drawn = calloc(MEM_PHYS_PAGES, sizeof *g->drawn);   // only what is written takes memory
  pthread_mutex_init(&g->free_mu, NULL);
  const XnTmHost h = {g, h_page_at, h_protect, h_export, h_convert, h_release, h_drop};
  if (!g->rows || !g->raw || !g->surf || !g->raw_at || !g->loaded || !g->drawn || !(g->tm = xnTmCreate(&h))) { free(g->drawn); free(g->rows); free(g->raw); free(g->surf); free(g->raw_at); free(g->loaded); free(g); return NULL; }
  pthread_rwlock_init(&g->copy_mu, NULL);
  const char *gate = getenv("XNATIVE_MEMGATE");
  if (gate && gate[0] >= '1' && gate[0] <= '3') { g->levels = 1; xnTmLevelsOn(g->tm); }
  execSetLeftOut(exec, left_out, g);
  if (g->levels && !(g->prev_rows = calloc(view_rows, sizeof *g->prev_rows))) abort();
  if (gate && gate[0] == '2' && !g_late && (g->stores = xnTmLateCreate(g->tm, &(XnTmLateHost){g, l_page_at, l_queued, l_executed, l_about}))) {
    g_late = g->stores;
    g_exec_store_note = late_store;
    g_exec_convert_note = late_convert;
  }
  const char *every = getenv("XNATIVE_TM_COUNT_EVERY");
  const char *async_home = getenv("XNATIVE_HOME_ASYNC");
  if (async_home && *async_home >= '0' && *async_home <= '2' && !async_home[1])
    __atomic_store_n(&g_xn_home_async, (uint32_t)(*async_home - '0'), __ATOMIC_RELAXED);
  if (every && every[0] >= '0' && every[0] <= '9') { g_xn_tm_count_every = (uint32_t)strtoul(every, NULL, 10); fprintf(stderr, "[SWITCHES] TM_COUNT_EVERY %u\n", g_xn_tm_count_every); }
  xnTmGuardOn(mem, g->tm);
  texSetOutside(tex, covers, g->tm);
  g->ops = (XnTmOps){g, op_take, op_give, op_row, op_name, op_sync_words, op_device, op_hold, op_let_go, op_sync, op_wrote, op_copied_next, op_copied_begin, op_copied_into, op_copied, op_surface, op_surface_wrote, op_home, op_over, op_made, op_barrier, op_no_news};
  g_xn_tm_ops = &g->ops;
  return g;
}
void xnTmGameDestroy(XnTmGame *g) {
  if (!g) return;
  xnTmGameStop(g);
  if (g->by_level) execLevelsDue(g->exec, NULL, NULL);
  g_xn_tm_ops = NULL;
  texSetOutside(g->tex, NULL, NULL);
  xnTmGuardOff(g->mem);
  if (g->stores) { g_exec_store_note = NULL; g_exec_convert_note = NULL; g_late = NULL; xnTmLateDestroy(g->stores); }
  xnTmDestroy(g->tm);
  pthread_rwlock_destroy(&g->copy_mu);
  for (TmRec *d = g->dead, *next; d; d = next) {   // bury emptied its slot and had to leave it
    next = d->next;
    if (atomic_load(rec_at(g, d->id, 0)) != d) { xnTmTexFree(d->layout); free(d); }
  }
  for (uint32_t c = 0; c < CHUNKS; c++) {
    _Atomic(TmRec *) *p = atomic_load(&g->recs[c]);
    for (uint32_t i = 0; p && i < CHUNK; i++) {
      TmRec *r = atomic_load(&p[i]);
      if (r && r != GONE) { xnTmTexFree(r->layout); free(r); }
    }
    free(p);
  }
  free(g->row_tex); free(g->prev_rows); free((void *)g->finest_by); free(g->rows); free(g->raw); free(g->surf); free(g->raw_at); free(g->loaded); free(g->drawn); free(g->held); free(g->mapped.v); free(g->empty); free(g->look); free(g->all); free(g->named); free(g);
}
