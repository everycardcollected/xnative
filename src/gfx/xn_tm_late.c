// See xn_tm_late.h.
#include "xn_tm_late.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xn_prof.h"

enum { PAGE = 65536, PART = 16384, BLOCK = 64 /* pages */, BUCKETS = 1 << 16, LOOK = 65536, PENDING = 4096, WAIT = 8, TOLD_MAX = 10, SHADERS = 8, SIZES = 10 };
// A time has 27 bits, 0 = never. FLAG: the part is in `pend`, or was told of; a conversion takes it away.
enum { CLOCK = (1u << 27) - 1, FLAG = 1u << 31 };
typedef struct Tex { struct Tex *next; uint32_t handle, id, parts; uint64_t va; _Atomic int ended; _Atomic uint32_t conv[]; } Tex;
typedef struct { Tex *t; uint64_t ver, at, f3d; uint32_t part, conv; } Pending;   // at: 0 = not yet known

struct XnTmLate {
  XnTm *tm;
  XnTmLateHost h;
  _Atomic(Tex *) by_handle[BUCKETS];   // the newest first; a texture's times stay until the end, for the executor reads them without a lock
  pthread_mutex_t mu;                  // `all`
  pthread_mutex_t look_mu;             // whoever looks or prints: look_*, `pend`, and the counts that are not atomic
  Tex **all;
  uint32_t nall, cap, look_tex, look_part;
  uint32_t clock;                      // the executor's
  // shader << 32 | log2 of the range << 27 | time; the blocks that a range covers wholly, the other pages it covers
  // wholly, and the parts of the rest
  _Atomic uint64_t *block, *page, *part;
  Pending pend[PENDING];
  uint32_t npend;
  uint64_t f3d;
  _Atomic uint64_t stores, ranged, blind, draws, ranges, bytes, sizes[SIZES], batches, followed, other, store_ns, conv_ns;
  uint64_t looked, rounds, candidates, no_room, cases, named, again, reported, ended, case_sizes[SIZES], frame_ns, max_ns, told;
  struct { uint32_t shader; uint64_t n; } who[SHADERS];
  uint64_t who_else;
};
#define ADD(x, n) atomic_fetch_add_explicit(&l->x, n, memory_order_relaxed)
#define GET(x) (unsigned long long)atomic_load_explicit(&l->x, memory_order_relaxed)
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint32_t bucket(uint32_t h) { return (h * 0x9e3779b1u) >> 16; }
static int not_before(uint32_t a, uint32_t b) { return ((a - b) & CLOCK) < CLOCK / 2; }
// 16 KiB or less, then four times as much each: 64 KiB, 256 KiB, .., 1 GiB, more.
static uint32_t size_bin(uint32_t log2) { const uint32_t k = log2 < 15 ? 0 : (log2 - 13) / 2; return k < SIZES ? k : SIZES - 1; }
static uint32_t log2_up(uint64_t n) { return n > 1 ? 64 - (uint32_t)__builtin_clzll(n - 1) : 0; }

XnTmLate *xnTmLateCreate(XnTm *tm, const XnTmLateHost *h) {
  XnTmLate *l = calloc(1, sizeof *l);
  if (!l) return NULL;
  l->tm = tm; l->h = *h; l->clock = 1;
  pthread_mutex_init(&l->mu, NULL);
  pthread_mutex_init(&l->look_mu, NULL);
  l->page = calloc(XN_TM_PAGES, sizeof *l->page);   // only what is written takes memory
  l->part = calloc(XN_TM_PAGES * 4ull, sizeof *l->part);
  l->block = calloc(XN_TM_PAGES / BLOCK, sizeof *l->block);
  if (!l->block || !l->page || !l->part) { xnTmLateDestroy(l); return NULL; }
  return l;
}
void xnTmLateDestroy(XnTmLate *l) {
  if (!l) return;
  for (uint32_t i = 0; i < BUCKETS; i++) for (Tex *t = atomic_load(&l->by_handle[i]), *next; t; t = next) { next = t->next; free(t); }
  pthread_mutex_destroy(&l->mu);
  pthread_mutex_destroy(&l->look_mu);
  free(l->all); free(l->block); free(l->page); free(l->part); free(l);
}

static Tex *find(XnTmLate *l, uint32_t handle) {
  Tex *t = atomic_load_explicit(&l->by_handle[bucket(handle)], memory_order_acquire);
  while (t && t->handle != handle) t = t->next;
  return t;
}
// Parts count from the start of the first page, as in XnTmClaim.index.
void xnTmLateMade(XnTmLate *l, uint32_t handle, uint32_t id, uint64_t va, uint64_t bytes) {
  const uint32_t parts = (uint32_t)((va % PAGE + bytes + PART - 1) / PART);
  Tex *t = calloc(1, sizeof *t + parts * sizeof t->conv[0]);
  if (!t) return;   // its conversions count as `other`
  t->handle = handle; t->id = id; t->parts = parts; t->va = va;
  pthread_mutex_lock(&l->mu);
  if (l->nall == l->cap) {
    const uint32_t cap = l->cap ? l->cap * 2 : 1024;
    Tex **all = realloc(l->all, cap * sizeof *all);
    if (!all) { pthread_mutex_unlock(&l->mu); free(t); return; }
    l->all = all; l->cap = cap;
  }
  l->all[l->nall++] = t;
  _Atomic(Tex *) *b = &l->by_handle[bucket(handle)];
  t->next = atomic_load_explicit(b, memory_order_relaxed);
  atomic_store_explicit(b, t, memory_order_release);
  pthread_mutex_unlock(&l->mu);
}
void xnTmLateEnded(XnTmLate *l, uint32_t handle) {
  Tex *t = find(l, handle);
  if (t) atomic_store_explicit(&t->ended, 1, memory_order_relaxed);
}

void xnTmLateConverted(XnTmLate *l, const GpuConvertJob *j, uint32_t n) {
  const uint64_t t0 = now_ns();
  l->clock = (l->clock + 1) & CLOCK;
  if (!l->clock) l->clock = 1;
  uint64_t followed = 0, other = 0;
  const Tex *last = NULL;
  for (uint32_t i = 0; i < n; i++) {
    if (j[i].to_title || !j[i].bytes) continue;
    Tex *t = last && last->handle == j[i].texture ? (Tex *)last : find(l, j[i].texture);
    if (!t || j[i].va < t->va) { other++; continue; }
    last = t;
    followed++;
    const uint64_t base = t->va / PAGE * PAGE;
    for (uint64_t k = (j[i].va - base) / PART, end = (j[i].va + j[i].bytes - 1 - base) / PART; k <= end && k < t->parts; k++)
      atomic_store_explicit(&t->conv[k], l->clock, memory_order_release);
  }
  ADD(batches, 1); ADD(followed, followed); ADD(other, other);
  ADD(conv_ns, now_ns() - t0);
}
void xnTmLateStore(XnTmLate *l, const uint64_t (*phys)[2], uint32_t n, uint32_t flags, uint32_t shader) {
  ADD(stores, 1);
  if (flags & XN_STORE_DRAW) ADD(draws, 1);
  else if (flags & XN_STORE_BLIND) ADD(blind, 1);
  if (!n) return;
  const uint64_t t0 = now_ns();
  ADD(ranged, 1);
  for (uint32_t i = 0; i < n; i++) {
    const uint64_t top = (uint64_t)XN_TM_PAGES * PAGE, lo = phys[i][0], hi = phys[i][1] < top ? phys[i][1] : top;
    if (hi <= lo) continue;
    const uint32_t size = log2_up(hi - lo);
    const uint64_t w = (uint64_t)shader << 32 | (uint64_t)(size < 31 ? size : 31) << 27 | l->clock;
    ADD(ranges, 1); ADD(bytes, hi - lo); ADD(sizes[size_bin(size)], 1);
    for (uint64_t p = lo / PAGE, end = (hi - 1) / PAGE; p <= end; p++) {
      const uint64_t at = p * PAGE;
      if (p % BLOCK == 0 && lo <= at && hi >= at + BLOCK * (uint64_t)PAGE) { atomic_store_explicit(&l->block[p / BLOCK], w, memory_order_release); p += BLOCK - 1; continue; }
      if (lo <= at && hi >= at + PAGE) { atomic_store_explicit(&l->page[p], w, memory_order_release); continue; }
      for (uint64_t k = (lo > at ? lo : at) / PART, last = ((hi < at + PAGE ? hi : at + PAGE) - 1) / PART; k <= last; k++) atomic_store_explicit(&l->part[k], w, memory_order_release);
    }
  }
  ADD(store_ns, now_ns() - t0);
}

static uint64_t newer(uint64_t a, uint64_t b) { return !b || (a && not_before((uint32_t)a & CLOCK, (uint32_t)b & CLOCK)) ? a : b; }
// The newest store that may have hit the part of the texture; 0 = none.
static uint64_t store_at(XnTmLate *l, const Tex *t, uint32_t part) {
  const uint64_t at = t->va / PAGE * PAGE + (uint64_t)part * PART;
  const uint32_t page = l->h.page_at(l->h.ctx, at);
  if (page >= XN_TM_PAGES) return 0;
  return newer(newer(atomic_load_explicit(&l->part[page * 4ull + part % 4], memory_order_acquire), atomic_load_explicit(&l->page[page], memory_order_acquire)),
               atomic_load_explicit(&l->block[page / BLOCK], memory_order_acquire));
}
static int is_later(uint64_t store, uint32_t conv) { return store && conv & CLOCK && not_before((uint32_t)store & CLOCK, conv & CLOCK); }

static void tell(XnTmLate *l, const Pending *p, uint64_t w, uint64_t f3d) {
  const uint32_t shader = (uint32_t)(w >> 32), size = (uint32_t)w >> 27;
  const int named = xnTmFirstMip(l->tm, p->t->id, 1) != UINT32_MAX;
  l->cases++;
  l->named += named;
  l->case_sizes[size_bin(size)]++;
  uint32_t k = 0;
  while (k < SHADERS && l->who[k].n && l->who[k].shader != shader) k++;
  if (k < SHADERS) { l->who[k].shader = shader; l->who[k].n++; } else l->who_else++;
  if (l->told++ >= TOLD_MAX) return;
  char about[160] = "";
  uint64_t at = p->t->va / PAGE * PAGE + (uint64_t)p->part * PART;
  if (at < p->t->va) at = p->t->va;
  l->h.about(l->h.ctx, p->t->id, at, about, sizeof about);
  fprintf(stderr, "[ALARM] store_not_reported MEM-20 f3d=%llu first_seen=%llu %s at=%llx part=%u named=%d shader=%08x range_kib_up_to=%llu batches_later=%u: the copy may be old\n", (unsigned long long)f3d,
          (unsigned long long)p->f3d, about, (unsigned long long)at, p->part, named, shader, ((1ull << size) + 1023) >> 10, ((uint32_t)w - p->conv) & CLOCK);
}
static void settle(XnTmLate *l, uint64_t f3d) {
  const uint64_t executed = l->h.executed(l->h.ctx);
  uint32_t left = 0;
  for (uint32_t i = 0; i < l->npend; i++) {
    Pending p = l->pend[i];
    // A conversion that the owner had planned when the part was seen is queued two frames later, and encoded behind `at`.
    if (!p.at && f3d >= p.f3d + 2) p.at = l->h.queued(l->h.ctx) + 1;
    if (!atomic_load_explicit(&p.t->ended, memory_order_relaxed) && (!p.at || f3d < p.f3d + WAIT || executed < p.at - 1)) { l->pend[left++] = p; continue; }
    if (atomic_load_explicit(&p.t->ended, memory_order_relaxed)) { l->ended++; continue; }
    const uint32_t conv = atomic_load_explicit(&p.t->conv[p.part], memory_order_acquire);
    if (conv != (p.conv | FLAG)) { l->again++; continue; }
    if (xnTmClaimVer(l->tm, p.t->handle, p.part) == p.ver) {   // the flag stays: counted once
      const uint64_t w = store_at(l, p.t, p.part);
      if (is_later(w, p.conv)) { tell(l, &p, w, f3d); continue; }
    }
    l->reported++;
    uint32_t was = conv;
    atomic_compare_exchange_strong(&p.t->conv[p.part], &was, p.conv);
  }
  l->npend = left;
}
void xnTmLateFrame(XnTmLate *l, uint64_t f3d) {
  if (pthread_mutex_trylock(&l->look_mu)) return;
  if (f3d == l->f3d) { pthread_mutex_unlock(&l->look_mu); return; }
  l->f3d = f3d;
  const uint64_t t0 = now_ns();
  settle(l, f3d);
  uint32_t turns = 0;
  for (uint32_t left = LOOK; left;) {
    pthread_mutex_lock(&l->mu);
    while (l->look_tex < l->nall && atomic_load_explicit(&l->all[l->look_tex]->ended, memory_order_relaxed)) { l->all[l->look_tex] = l->all[--l->nall]; l->look_part = 0; }
    Tex *t = l->look_tex < l->nall ? l->all[l->look_tex] : NULL;
    pthread_mutex_unlock(&l->mu);
    if (!t) {
      l->look_tex = l->look_part = 0;
      l->rounds++;
      if (turns++ || !l->nall) break;   // not the same part twice
      if (left < LOOK) break;
      continue;
    }
    for (; l->look_part < t->parts && left; l->look_part++, left--) {
      const uint32_t part = l->look_part, conv = atomic_load_explicit(&t->conv[part], memory_order_acquire);
      if (!conv || conv & FLAG) continue;
      l->looked++;
      if (!is_later(store_at(l, t, part), conv)) continue;
      const uint64_t ver = xnTmClaimVer(l->tm, t->handle, part);
      if (!ver) continue;   // reported, or nobody needs it
      if (l->npend == PENDING) { l->no_room++; continue; }   // seen again in the next round
      uint32_t was = conv;
      if (!atomic_compare_exchange_strong(&t->conv[part], &was, conv | FLAG)) continue;
      l->pend[l->npend++] = (Pending){.t = t, .ver = ver, .f3d = f3d, .part = part, .conv = conv};
      l->candidates++;
    }
    if (l->look_part >= t->parts) { l->look_part = 0; l->look_tex++; } else break;
  }
  const uint64_t ns = now_ns() - t0;
  l->frame_ns += ns;
  if (ns > l->max_ns) l->max_ns = ns;
  pthread_mutex_unlock(&l->look_mu);
}
int xnTmLateLine(XnTmLate *l, uint64_t f3d, char *out, uint32_t cap) {
  static const char *const size[SIZES] = {"16K", "64K", "256K", "1M", "4M", "16M", "64M", "256M", "1G", "more"};
  pthread_mutex_lock(&l->look_mu);
#define N(x) (unsigned long long)l->x
  uint32_t n = (uint32_t)snprintf(out, cap, "[TM_LATE] f3d=%llu MEM-20=%llu named=%llu by=buffers,per_part_and_texture candidates=%llu waiting=%u reported=%llu converted_again=%llu ended=%llu no_room=%llu "
      "looked=%llu rounds=%llu conversions=%llu not_followed=%llu batches=%llu stores=%llu ranged=%llu blind=%llu draws=%llu ranges=%llu range_mib=%.0f store_ms=%.1f conv_ms=%.1f look_ms=%.1f look_max_ms=%.2f",
      (unsigned long long)f3d, N(cases), N(named), N(candidates), l->npend, N(reported), N(again), N(ended), N(no_room), N(looked), N(rounds), GET(followed), GET(other), GET(batches),
      GET(stores), GET(ranged), GET(blind), GET(draws), GET(ranges), (double)GET(bytes) / (1 << 20), (double)GET(store_ns) / 1e6, (double)GET(conv_ns) / 1e6, (double)l->frame_ns / 1e6, (double)l->max_ns / 1e6);
  for (uint32_t k = 0; k < SIZES && n < cap; k++) n += (uint32_t)snprintf(out + n, cap - n, "%s%s=%llu/%llu", k ? " " : " | ranges/cases up to ", size[k], GET(sizes[k]), N(case_sizes[k]));
  for (uint32_t k = 0; k < SHADERS && l->who[k].n && n < cap; k++) n += (uint32_t)snprintf(out + n, cap - n, "%s%08x=%llu", k ? " " : " | cases by shader ", l->who[k].shader, N(who[k].n));
  if (l->who_else && n < cap) n += (uint32_t)snprintf(out + n, cap - n, " others=%llu", N(who_else));
#undef N
  pthread_mutex_unlock(&l->look_mu);
  return (int)n;
}
