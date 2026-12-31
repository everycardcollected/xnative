// Does a texture ever show an empty level, a wrong level or another texture's content, in any frame, while its
// Metal texture is made anew? On the real GPU, through the calls the game's side makes (gfx_desc.c, xn_tm_game.c).
//
//   test_tm_frames            the orders below one by one, then 40 random runs
//   test_tm_frames orders     only the orders
//   test_tm_frames order K N  only the order K (from 0), N times
//   test_tm_frames cost       what a row change on the GPU costs while two queues are busy; judges nothing but the looks
//   test_tm_frames N [M]      the random run with seed N, or the seeds N to M - 1
// A seed's rest by 4 says what is made anew while looks are under way: 0 everything, 1 only finer, 2 only moves, 3 only smaller.
// XNATIVE_ASYNC_COMPUTE=1 is the game's setting (three queues of Metal), 0 the other one; XNATIVE_TM_DIRECT=1 writes conversions
// directly, FRAMES_SWITCH=1 changes that by chance. Needs XN_GPU_LEASE_HELD=1; at most 3 GiB.
//
// Every texel of a texture says its texture and the game's level. A look reads, through rows of the view table alone, one texel of every
// level the row shows, many times while other work goes on. A softer level than the finest named is allowed. Never allowed: an empty level,
// a level that says it is another one, or another texture's content.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <execinfo.h>
#include <malloc/malloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"
#include "tex.h"
#include "tex_internal.h"
#include "exec.h"
#include "exec_dev.h"
#include "xn_tm.h"
#include "xn_tm_direct.h"
#include "xn_tm_tex.h"
#include "xn_texmem_parts.h"

static int planted(const char *what) { const char *p = getenv("FRAMES_PLANT"); return p && !strcmp(p, what); }
uint32_t xnTexmemParts(void) { return planted("before") ? XN_TEXMEM_PARTS & ~XN_TEXMEM_SAME_STAGED : XN_TEXMEM_PARTS; }   // instead of the weak one in exec.c

enum { LEVELS = 13, ROWS = 4, PAGES = 1600, MOST = 40, FLIGHTS = 24, SAY = 14, VIEW_ROWS = 65536, PLAIN = 2 };   // PLAIN: the third kind in Shape.bc1, RGBA8
static const uint64_t LOOKS_AT = 96ull << 20;          // a slot of 16 KiB per flight: items, results, the mark
typedef struct { uint32_t row, end, id, bc1; } Item;
typedef struct { uint64_t items_va, out_va, msc; uint32_t n, reps, seed, pad; } Look;
typedef struct { uint32_t reads, zero, wrong, finest, coarsest, sample, where, id, changed, pad[3]; } Seen;
_Static_assert(sizeof(Seen) == 48 && sizeof(Seen) * 40 <= 4096, "as in tm_frames.metal");

static id<MTLDevice> dev;
static Mem *mem;
static Exec *ex;
static ExecHandle looker, drawer;                      // the same look as a dispatch and as a draw; drawer is made when an order needs it
static int look_draws, look_nothing;                   // the next looks: as indirect draws; at slots that hold the empty view
static NSString *beside;                               // the program's folder
static uint64_t io, msc_table, step, marks;
static uint32_t next_row = 1, fails, empties, seed_now, looks_done, softer, under, over, staged;
static uint64_t reads;
static uint32_t not_run;                               // orders and seeds whose case was not reached: they say nothing
static const char *order_now = "random";
static uint32_t said_of_order;                          // three failures of each order and seed are told in full
static _Atomic uint32_t engine_faults;
static char engine_said[256];
// One of the engine's queues stands still: it waits for an event that only this program signals. For orders of the queues among themselves:
// what has to wait for the queue has not ended while it stands, however fast the GPU is. let_go comes before every wait for the engine.
static id<MTL4CommandQueue> hw_queue[3];               // as in ExecMetal.hw: queue 0, the compute queue, the uploads' queue
static const volatile uint64_t *hw_last[3];            // the last ticket that Metal has got for each, ExecHwQueue.signaled_ev
static id<MTLSharedEvent> held, passed;
static uint64_t held_to, passes;
static void let_go(void) { if (held) held.signaledValue = held_to; }
static void hold(uint32_t k) {
  const uint64_t n = ++held_to;
  [hw_queue[k] waitForEvent:held value:n];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * (int64_t)NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ if (held.signaledValue < n) held.signaledValue = n; });   // never for ever
}
static void pass(uint32_t k) { [hw_queue[k] signalEvent:passed value:++passes]; }   // is it past what it was given until now?
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said); let_go(); if (ex) { execGate(ex, 0); execDrain(ex); } _exit(MEM_LIMIT_BROKEN); }
static uint64_t rng;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 16); }
static uint32_t at_level(uint32_t v, uint32_t m) { return v >> m ? v >> m : 1; }
static uint32_t blocks(uint32_t v, uint32_t m, uint32_t kind) { const uint32_t k = kind == PLAIN ? 1 : 4; return (at_level(v, m) + k - 1) / k; }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
// Where the memory is: one line at the end of each order and seed, at each further 256 MiB of footprint, and at the memory limit. The
// footprint also counts heaps that were released and that macOS has not taken back yet; malloc says whether it is this process that grows.
static uint64_t mem_said;                              // the footprint of the last line
static void mem_line(const char *when) {
  static uint64_t t0;
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), foot = mem_limit_footprint();
  if (!t0) t0 = now;
  mem_said = foot;
  malloc_statistics_t m = {0};
  malloc_zone_statistics(NULL, &m);
  ExecPlacesStats p = {0};
  if (ex) execPlacesStats(ex, &p);
  printf("[FRAMES_MEM] t=%.3f s, %s %s, seed %u, step %llu: footprint=%.1f metal=%.1f malloc_in_use=%.1f malloc_allocated=%.1f since=%.1f since_most=%.1f heaps=%.1f MiB | places made=%llu returned=%llu prompts=%llu\n",
         (double)(now - t0) / 1e9, when, order_now, seed_now, step, (double)foot / 1048576, (double)dev.currentAllocatedSize / 1048576, (double)m.size_in_use / 1048576, (double)m.size_allocated / 1048576,
         (double)p.since_bytes / 1048576, (double)p.since_most / 1048576, (double)p.heap_bytes / 1048576, p.made, p.returned, p.prompts);
}
static int limit_idle(uint64_t ns) {
  static int said;
  if (!said++) mem_line("the memory limit in");       // the test's own thread, and it holds no lock
  let_go(); execGate(ex, 0); return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static void *guest(uint64_t va, size_t n, int how) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, how, &bad);
  if (!p) stop("the guest's memory cannot be used");
  return p;
}

// textures
typedef struct { uint32_t w, h, levels, bc1; TexDesc d; TexLayout l; uint32_t *where[LEVELS]; } Shape;   // where: the guest's block of each block
typedef struct {
  Shape *s; XnTmTex *t; ExecHandle h, view[ROWS];
  uint32_t own[16], nown;                              // rows of single slots (own_row)
  uint64_t va; uint32_t id, row[ROWS], shown;          // shown: the first level the slot's descriptor names now (its row is row[shown])
  uint32_t version, swapped;                           // swapped: red and green change places in memory (staged_early)
  char said[SAY][72]; uint32_t nsaid;
} T;
static T tex[MOST];
static uint32_t ntex;
#define SAID(x, ...) do { char *_s = (x)->said[(x)->nsaid++ % SAY]; const int _n = snprintf(_s, 72, "%llu ", step); snprintf(_s + _n, 72 - (size_t)_n, __VA_ARGS__); } while (0)

static Shape *shape(uint32_t w, uint32_t h, uint32_t bc1) {
  static Shape all[16];
  static uint32_t n;
  for (uint32_t i = 0; i < n; i++) if (all[i].w == w && all[i].h == h && all[i].bc1 == bc1) return &all[i];
  if (n == 16) stop("too many shapes");
  Shape *s = &all[n++];
  char why[96] = "";
  s->w = w; s->h = h; s->bc1 = bc1;
  for (s->levels = 1; MAX(w, h) >> s->levels; s->levels++) {}
  s->d = (TexDesc){.format = bc1 == PLAIN ? 28 : bc1 ? 71 : 98, .dimension = 2, .width = w, .height = h, .depth = 1, .levels = s->levels, .slices = 1, .samples = 1, .mode = 27};
  if (s->levels > LEVELS || texLayout(&s->d, &s->l, why) != TEX_OK) stop(why);
  // The layout is a permutation of blocks: numbered blocks in, and untiled, say where each one lies.
  const uint32_t b = bc1 == PLAIN ? 4 : bc1 ? 8 : 16;
  uint8_t *in = calloc(1, s->l.bytes), *out = malloc((size_t)blocks(w, 0, bc1) * blocks(h, 0, bc1) * b);
  if (!in || !out) stop("no memory");
  for (uint64_t i = 0; i < s->l.bytes / b; i++) memcpy(in + i * b, &(uint32_t){(uint32_t)i}, 4);
  for (uint32_t m = 0; m < s->levels; m++) {
    const uint32_t k = blocks(w, m, bc1) * blocks(h, m, bc1);
    if (texUntile(&s->d, &s->l, 0, m, in, out, (size_t)blocks(w, m, bc1) * b) != TEX_OK || !(s->where[m] = malloc(k * 4))) stop("texUntile");
    for (uint32_t i = 0; i < k; i++) memcpy(&s->where[m][i], out + (size_t)i * b, 4);
  }
  free(in); free(out);
  return s;
}
// Every block of level m of x gets one colour: red the level + 1, green the texture, blue the version.
static void paint(T *x, uint32_t m) {
  const uint32_t r = x->swapped ? x->id : m + 1, g = x->swapped ? m + 1 : x->id, b = x->version & 31;
  uint64_t v[2] = {0};
  if (x->s->bc1 == PLAIN) v[0] = (r << 1 | 1) | (g << 1 | 1) << 8 | (b << 1 | 1) << 16 | 0xffu << 24;   // read like BC7
  else if (x->s->bc1) v[0] = (uint64_t)(r << 11 | g << 5 | b) * 0x10001u;                                                     // both ends the same, all indices 0
  else { v[0] = 1ull << 6 | (uint64_t)(r | r << 7) << 7 | (uint64_t)(g | g << 7) << 21 | (uint64_t)(b | b << 7) << 35 | 0x3fffull << 49 | 1ull << 63; v[1] = 1; }   // mode 6
  uint8_t *p = guest(x->va, x->s->l.bytes, MEM_W);
  const uint32_t n = blocks(x->s->w, m, x->s->bc1) * blocks(x->s->h, m, x->s->bc1), size = x->s->bc1 == PLAIN ? 4 : x->s->bc1 ? 8 : 16;
  for (uint32_t i = 0; i < n; i++) memcpy(p + (size_t)x->s->where[m][i] * size, v, size);
  memHostEnd(mem, x->va, x->s->l.bytes);
}
enum { UPLOAD, REVIVE, EARLY, QUEUE0 };   // QUEUE0: in one of queue 0's tickets, where the engine moves and shrinks
// part: 0 all bytes, 1 the first half of each level's, 2 the second, 3 the first tile and a part of the next: not in whole tiles.
static void convert(T *x, uint32_t mask, int way, int part) {
  static GpuConvertJob *j; static uint32_t cap;
  uint32_t k = 0;
  XnTmMip mip[LEVELS * 2];
  const uint32_t nm = xnTmTexMips(x->t, mip, LEVELS * 2);
  for (uint32_t i = 0; i < nm; i++) {
    if (!(mask >> mip[i].mip & 1)) continue;
    const uint64_t mid = mip[i].at + mip[i].bytes / 2 / 65536 * 65536;
    const XnTmRange r = {.id = x->id, .handle = x->h, .va = x->va, .lo = part == 2 ? mid : mip[i].at, .hi = part == 1 ? mid : part == 3 ? mip[i].at + 65536 + 4096 : mip[i].at + mip[i].bytes, .mips = 1u << mip[i].mip};
    if (r.lo >= r.hi) continue;
    const uint32_t n = xnTmTexJobs(x->t, &r, 0, NULL, 0);
    if (k + n > cap && !(j = realloc(j, (cap = (k + n) * 2) * sizeof *j))) stop("no memory");
    k += xnTmTexJobs(x->t, &r, 0, j + k, n);
  }
  uint32_t o = 0;
  for (uint32_t i = 0; i < k; i++) if (mask >> j[i].level & 1) j[o++] = j[i];   // the small levels share their bytes
  if (!o) return;
  if (getenv("FRAMES_SWITCH")) __atomic_store_n(&g_xn_tm_direct_ask, rnd() & 1, __ATOMIC_RELAXED);
  memLimitCheck();
  SAID(x, "converts levels %x%s, %u jobs, %s", mask, part ? part == 1 ? ", first half" : part == 2 ? ", second half" : ", part of a tile" : "", o, (const char *[]){"upload", "revive", "early", "on queue 0"}[way]);
  if (way == QUEUE0) { execConvertAsyncOnQueue(ex, 0, j, o, NULL, NULL); return; }
  if (way == REVIVE) execConvertMaintRevive(ex, j, o); else if (way == EARLY) execConvertMaintEarlyRo(ex, j, o); else execConvertMaintUpload(ex, j, o);
}
static uint32_t from(const T *x, uint32_t m) { return ((1u << x->s->levels) - 1) & ~((1u << m) - 1); }   // the levels from m on
static void name(T *x, uint32_t m) { SAID(x, "names level %u", m); execTextureFirst(ex, x->h, m, 0); }
static void give_back(T *x, uint32_t m) { SAID(x, "gives back all before level %u", m); execTextureFirst(ex, x->h, m, 1); x->shown = m;
}
static void make(T *x, Shape *s, uint32_t id, uint64_t va) {
  char why[96] = "";
  *x = (T){.s = s, .id = id, .va = va};
  if (!(x->t = xnTmTexMake(&s->d, why))) stop(why);
  for (uint32_t m = 0; m < s->levels; m++) paint(x, m);
}
// The texture and its rows, without storage: nothing is converted yet.
static int whole;                                      // 1: a texture that always has all its levels
static void open_rows(T *x) {
  TexFormat f; char why[96];
  if (texFormat(x->s->d.format, &f, why) != TEX_OK) stop(why);
  const ExecTextureDesc td = {.format = f.metal, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, .width = x->s->w, .height = x->s->h, .depth = 1,
                              .levels = x->s->levels, .slices = 1, .samples = 1};
  x->h = whole ? 0 : execTextureLazyByLevel(ex, &td);
  if (!x->h && (x->h = execTextureLazy(ex, &td))) execTexturePlace(x->h);
  if (!x->h) stop("no texture");
  for (uint32_t b = 0; b < ROWS; b++) {
    x->view[b] = b ? execTextureView(ex, x->h, f.metal, b, x->s->levels - b, 0, 1) : 0;
    x->row[b] = next_row++;
    if (next_row >= VIEW_ROWS || (b && !x->view[b]) || !execViewRow(ex, x->row[b], 1, b ? x->view[b] : x->h, 0, 0, 0)) stop("no row");
  }
  SAID(x, "made, handle %u", x->h);
}
// The slot shows `first` and what is behind it.
static void open_(T *x, uint32_t first) {
  open_rows(x);
  x->shown = first;
  name(x, first);
  convert(x, from(x, first), REVIVE, 0);
}
static void close_(T *x) {
  SAID(x, "released");
  for (uint32_t k = 0; k < ROWS; k++) { execRowReleaseAfterQueued(ex, x->row[k]); if (x->view[k]) execReleaseAfterQueued(ex, x->view[k]); }
  while (x->nown) execRowReleaseAfterQueued(ex, x->own[--x->nown]);
  execReleaseAfterQueued(ex, x->h);
  x->h = 0;
}
// FRAMES_OWN=1: as with XNATIVE_TEXMEM=...-ownrow. A second row of the view that x shows, staged over old_row (0: the empty view). 0: refused.
static int own_on;
static uint32_t own_made;
static uint32_t own_row(T *x, uint32_t old_row, int late) {   // late: a planted fault, it is not staged and shows x at once
  const uint32_t r = next_row++, b = x->shown;
  if (x->nown == 16) stop("too many rows of slots' own");
  if (next_row >= VIEW_ROWS || !execViewRow(ex, r, 1, b ? x->view[b] : x->h, 0, 0, 0)) stop("no row");
  x->own[x->nown++] = r;
  if (!late && !execStageViewRowForUpload(ex, x->h, r, 1, old_row, old_row != 0, 0)) return 0;
  own_made++;
  return r;
}

// looks
static uint64_t made_anew(void) { ExecLevelsStats s; execLevelsStats(ex, &s); return s.finer + s.coarser + s.moved; }
static void free_stream(ExecStream *s, void *ctx) { (void)ctx; free(s); }   // the stream is the first member of what was allocated
typedef struct { uint64_t mark, step, anew; uint32_t n, queue, reps, none, nothing, older, strict, either, base[MOST]; T *of[MOST]; ExecHandle h[MOST]; } Flight;   // nothing: it has to find the empty view; strict: 1 + the finest level it may show, and nothing softer than base
static uint32_t either_saw[2][3];                      // Flight.either 1, 2: the first texture, the second, neither (written_once)
static uint32_t wrong_looks[4];                        // Flight.older: 0 all others, 1 older work that ran when its slot was written, 2 that was queued, 3 work between two writes of a slot (same_twice)
static Flight flight[FLIGHTS];
static uint64_t slot_va(uint32_t f) { return io + LOOKS_AT + f * 16384ull; }
static void submit(uint32_t q, ExecStream *s) { if (atomic_load(&mem_limit_foot) > mem_said + (256ull << 20)) mem_line("more in"); memLimitCheck(); s->version = EXEC_VERSION; if (!execSubmit(ex, q, s)) stop("a submit was refused"); }
static void judge(Flight *f, uint32_t i) {
  const Seen *all = guest(slot_va(i) + 4096, f->n * sizeof *all, MEM_R);
  if (f->either) {                                     // both items name the same row; the look has to find one of the two textures, whole
    int ok[2];
    for (uint32_t k = 0; k < 2; k++) ok[k] = all[k].reads && !all[k].zero && !all[k].wrong && (k ? all[k].finest >= f->strict - 1 && all[k].coarsest <= f->base[k] : all[k].finest >= f->base[k]);
    const uint32_t saw = ok[0] ? 0 : ok[1] ? 1 : 2;
    either_saw[f->either - 1][saw]++;
    looks_done++;
    if (saw == 2 || (saw && f->either == 1)) { fails++; fprintf(stderr, "FAIL %s, step %llu: the older work found %s\n", order_now, f->step, saw == 1 ? "the new texture, though its fence came first" : "neither the old nor the whole new texture"); }
    f->none = 1;
  }
  for (uint32_t k = 0; k < f->n && !f->none; k++) {
    const Seen o = all[k];
    const T *x = f->of[k];
    looks_done++; reads += o.reads;
    under += o.changed != 0;                           // its Metal texture was made anew while this work ran
    softer += o.coarsest > f->base[k];
    if (o.coarsest > f->base[k] && getenv("FRAMES_TELL")) printf("    step %llu, look %llu, queue %u, row of level %u: showed first level %u to %u\n", f->step, f->mark, f->queue, f->base[k], o.finest, o.coarsest);
    if (f->nothing ? o.reads && o.zero == o.reads : o.reads && !o.zero && !o.wrong && (f->strict ? o.finest >= f->strict - 1 && o.coarsest <= f->base[k] : o.finest >= f->base[k])) continue;
    wrong_looks[f->older]++;
    if (f->nothing && said_of_order < 3) fprintf(stderr, "FAIL the slot held the empty view, and the look found something else:\n");
    empties += o.zero != 0;
    fails++;
    if (said_of_order++ >= 3) continue;
    fprintf(stderr, "FAIL %s, seed %u, step %llu, look %llu, queue %u: texture %u, handle %u (%ux%u %s), row of level %u on: %u reads, %u empty, %u wrong; first at level %u, %u shown, %s table, %s Metal texture as in this look's first read, says level %d texture %u; rows showed first level %u to %u\n", order_now, seed_now,
            f->step, f->mark, f->queue, x->id, f->h[k], x->s->w, x->s->h, x->s->bc1 == PLAIN ? "RGBA8" : x->s->bc1 ? "BC1" : "BC7", f->base[k], o.reads, o.zero, o.wrong, o.where & 255, o.where >> 8 & 255, o.where >> 16 & 1 ? "converted shaders'" : "plain", o.where >> 17 & 1 ? "not the same" : "the same", (int)(o.sample & 255) - 1,
            o.sample >> 8 & 255, o.finest, o.coarsest);
    if (x->h != f->h[k]) fprintf(stderr, "       it was released since this look was handed over; below also what came later (handle now %u)\n", x->h);
    for (uint32_t s = x->nsaid > SAY ? x->nsaid - SAY : 0; s < x->nsaid; s++) fprintf(stderr, "       %s\n", x->said[s % SAY]);
  }
  memHostEnd(mem, slot_va(i) + 4096, f->n * sizeof *all);
}
static int look_ended(uint32_t i) {
  if (!flight[i].mark) return 1;
  const uint64_t v = *(volatile uint64_t *)guest(slot_va(i) + 8192, 8, MEM_R);
  memHostEnd(mem, slot_va(i) + 8192, 8);
  if (v != flight[i].mark) return 0;
  over += made_anew() != flight[i].anew;               // textures were made anew between its submit and its end
  judge(&flight[i], i);
  flight[i] = (Flight){0};
  return 1;
}
static void drain(void) { execDrain(ex); for (uint32_t i = 0; i < FLIGHTS; i++) if (!look_ended(i)) stop("a look has not ended"); }
static void room(uint32_t n) { for (;;) { uint32_t k = 0; for (uint32_t i = 0; i < FLIGHTS; i++) k += look_ended(i); if (k >= n) return; usleep(50); } }
// Reads n rows: row base[k] of of[k]. The dispatch names no texture; it finds them in the table alone.
static Flight *look(uint32_t q, uint32_t n, T *const *of, const uint32_t *base, uint32_t reps) {
  uint32_t i = 0;
  room(1);
  while (flight[i].mark) i++;
  Flight *f = &flight[i];
  *f = (Flight){.mark = ++marks, .step = step, .anew = made_anew(), .n = n, .queue = q, .reps = reps, .nothing = look_nothing != 0};
  uint8_t *p = guest(slot_va(i), 16384, MEM_W);
  memset(p, 0, 8192);
  for (uint32_t k = 0; k < n; k++) {
    f->of[k] = of[k]; f->base[k] = base[k]; f->h[k] = of[k]->h;
    ((Item *)p)[k] = (Item){look_nothing ? 0 : of[k]->row[base[k]], of[k]->s->levels, of[k]->id, of[k]->s->bc1 == 1};
    ((Seen *)(p + 4096))[k].finest = ~0u;
    if (of[k]->nsaid && strstr(of[k]->said[(of[k]->nsaid - 1) % SAY], " read from")) of[k]->nsaid--;   // of several in a row, the last
    SAID(of[k], "read from level %u on, queue %u, %u times", base[k], q, reps);
  }
  memHostEnd(mem, slot_va(i), 16384);
  struct { ExecStream s; ExecOp op[2]; ExecDispatch d; ExecPass p; ExecDraw w; ExecRaster r; ExecBind b; ExecLabel l; _Alignas(256) uint8_t up[256]; } *m = NULL;
  if (posix_memalign((void **)&m, 256, sizeof *m)) stop("no memory");
  memset(m, 0, sizeof *m);
  const Look lk = {slot_va(i), slot_va(i) + 4096, msc_table, n, reps, rnd(), 0};
  memcpy(m->up, &lk, sizeof lk);
  m->op[0] = (ExecOp){EXEC_OP_DISPATCH, 0}; m->op[1] = (ExecOp){EXEC_OP_LABEL, 0};
  m->b.compute = (ExecStageData){.user_at = 0, .user_words = sizeof lk / 4};
  m->d = (ExecDispatch){.pipeline = looker, .bind = 0, .count = {(n + 7) / 8, (reps + 7) / 8, 1}};
  m->l = (ExecLabel){.va = slot_va(i) + 8192, .value = f->mark, .bytes = 8};
  m->s = (ExecStream){.nops = 2, .ops = m->op, .ndispatches = 1, .dispatches = &m->d, .nbinds = 1, .binds = &m->b, .nlabels = 1, .labels = &m->l, .upload = m->up, .upload_bytes = 256, .done = free_stream};
  if (look_draws) {
    const uint32_t args[4] = {3, (uint32_t)(((uint64_t)n * reps + 1048575) >> 20), 0, 0};
    memcpy((uint8_t *)guest(slot_va(i) + 8448, sizeof args, MEM_W), args, sizeof args);
    memHostEnd(mem, slot_va(i) + 8448, sizeof args);
    m->op[0] = (ExecOp){EXEC_OP_PASS, 0};
    m->b.compute = (ExecStageData){0};
    m->b.pixel = (ExecStageData){.user_at = 0, .user_words = sizeof lk / 4};
    m->r = (ExecRaster){.viewport = {0, 0, 1024, 1024, 0, 1}, .scissor = {0, 0, 1024, 1024}, .depth_bounds = {0, 1}, .depth_clip = 1, .topology = 4, .shading_rate = {1, 1}};
    m->w = (ExecDraw){.pipeline = drawer, .flags = EXEC_DRAW_INDIRECT, .args_va = slot_va(i) + 8448, .args_stride = 16, .args_max = 1};
    m->p = (ExecPass){.width = 1024, .height = 1024, .layers = 1, .draws = 1};
    m->s.ndispatches = 0; m->s.dispatches = NULL;
    m->s.npasses = 1; m->s.passes = &m->p; m->s.ndraws = 1; m->s.draws = &m->w; m->s.nrasters = 1; m->s.rasters = &m->r;
  }
  submit(q, &m->s);
  return f;
}
static Flight *look1(uint32_t q, T *x, uint32_t base, uint32_t reps) { return look(q, 1, &x, &base, reps); }
static void look_all(uint32_t q, uint32_t reps) {
  T *of[MOST]; uint32_t base[MOST], k = 0;
  for (uint32_t i = 0; i < ntex; i++) if (tex[i].h) { of[k] = &tex[i]; base[k++] = tex[i].shown; }
  look(q, k, of, base, reps);
}
static void tick(void) {
  struct { ExecStream s; ExecOp op; ExecLabel l; } *m = calloc(1, sizeof *m);
  if (!m) stop("no memory");
  m->op = (ExecOp){EXEC_OP_LABEL, 0};
  m->l = (ExecLabel){.va = io + LOOKS_AT + (1ull << 20), .value = 1, .bytes = 4};
  m->s = (ExecStream){.nops = 1, .ops = &m->op, .nlabels = 1, .labels = &m->l, .done = free_stream};
  submit(0, &m->s);
}
static void settle(int n) { for (int i = 0; i < n; i++) { tick(); (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); drain(); execPlacesLook(ex); usleep(300); } }

// Textures nobody looks at. They spread the others over several shared heaps, and when they go, heaps are nearly empty and the rest has
// to move. They are filled with the bytes of the textures, so a place shown too early shows another texture.
enum { FILLERS = 160 };
static ExecHandle filler[FILLERS];
static void more_fillers(uint32_t n) {
  const ExecTextureDesc td = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 512, .height = 512, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
  for (uint32_t i = 0; i < FILLERS && n; i++) {
    if (filler[i]) continue;
    if (!(filler[i] = execTextureLazy(ex, &td))) stop("no texture");
    execTexturePlace(filler[i]);
    if (!execTextureMaterialize(ex, filler[i])) stop("no storage");
    struct { ExecStream s; ExecOp op; ExecCopy c; } *m = calloc(1, sizeof *m);
    if (!m) stop("no memory");
    m->op = (ExecOp){EXEC_OP_COPY, 0};
    m->c = (ExecCopy){.kind = EXEC_COPY_TO_TEXTURE, .to_texture = filler[i], .from_va = io + (rnd() % 60 << 20), .bytes = 1 << 20, .row_bytes = 2048, .size = {512, 512, 1}};
    m->s = (ExecStream){.nops = 1, .ops = &m->op, .ncopies = 1, .copies = &m->c, .done = free_stream};
    submit(0, &m->s);
    n--;
  }
}
static void fewer_fillers(uint32_t of_ten) { for (uint32_t i = 0; i < FILLERS; i++) if (filler[i] && rnd() % 10 < of_ten) { execReleaseAfterQueued(ex, filler[i]); filler[i] = 0; } }

static int given(uint32_t k, uint64_t than) {          // whether Metal has got a ticket behind this one for queue k
  for (int i = 0; i < 20000 && *hw_last[k] <= than; i++) usleep(50);
  return *hw_last[k] > than;
}
// What gfx_desc.c calls before a slot gets x, in its order: an upload that is still queued goes ahead, and an early one that Metal already has
// comes into the order of later work; exec.c does not leave out what a row shows (shown_by_row), so here the second call changes nothing. In an
// engine without that rule it decides early-upload-running: right with it (test_tm_frames_no_rule), wrong when FRAMES_NO_PROMOTE leaves it out
// (test_tm_frames_no_promote). Returns whether older work can still read the slot.
static int slot_asks(T *x) {
  (void)execBoostMaintUploadForTex(ex, x->h);
#ifndef FRAMES_NO_PROMOTE
  execPromoteDsEarlyForTex(ex, x->h);
#endif
  return execTexUploadNeedsWait(ex, x->h);
}
// The game writes a finer descriptor of the same texture into a slot in use (gfx_desc.c, prepareSvWordsLocked): the level is named, its
// conversion queued, and because older draws still read the slot, the new row shows what the old one shows until then.
// split: in two items, and a draw that was handed over between them. The gate is shut then.
// stands: the uploads' queue stands still until let_go, and the slot is written only when Metal has the conversion.
static uint32_t early_with_metal;                      // slots written while an early upload was with Metal and stood still, and nothing older was under way
static void finer(T *x, uint32_t to, int way, int split, Flight *older, int stands) {
  const uint32_t was = x->shown;
  const uint64_t uploads = stands ? *hw_last[2] : 0;
  if (stands) hold(2);
  name(x, to);
  Flight *between = NULL;
  convert(x, from(x, to) & ~from(x, was), way, split);
  if (split) { between = look1(rnd() & 1, x, to, 64); convert(x, from(x, to) & ~from(x, was), way, 2); }
  // A row that cannot be staged goes into the slot when the conversion has ended; until then older draws find the old row there. So a
  // look that was handed over before, with the new row, counts only if it was staged.
  const int with_metal = stands && given(2, uploads);
  const int wait = slot_asks(x), ok = wait && execStageViewRowForUpload(ex, x->h, x->row[to], 1, x->row[was], 1, 0);
  early_with_metal += with_metal && !wait;
  SAID(x, "the slot goes from level %u to %u, %s", was, to, ok ? "row staged" : wait ? "after waiting" : "at once");
  if (!ok) {
    if (older) older->none = 1;
    if (between) between->none = 1;
    execGate(ex, 0);
    if (wait) (void)execWaitTexPublication(ex, x->h);
  }
  staged += ok != 0;
  x->shown = to;
}

// the suspected orders, one by one
static T *fresh(uint32_t first) { T *x = &tex[0]; if (x->h) close_(x); settle(3); open_(x, first); drain(); look1(0, x, first, 64); drain(); return x; }
// Work under way on queue 0 reads all textures; nothing is newly named. Meanwhile uploads of another texture make the engine move or
// shrink them. The levels are written again just before, into the place they are about to leave.
static void others(int shrink, int write_first) {
  for (uint32_t i = 1; i < ntex; i++) { if (tex[i].h) close_(&tex[i]); }
  settle(4);
  for (uint32_t i = 1; i < ntex; i++) { open_(&tex[i], shrink ? 0 : tex[i].s->w > 1024 ? 2 : rnd() % 2); if (!shrink) more_fillers(4); }
  drain();
  fewer_fillers(9);
  // Other textures go: their memory is what the new ones get.
  for (uint32_t i = 1; i < ntex; i++) if (rnd() % 3 == 0) close_(&tex[i]);
  settle(4);
  if (shrink) for (uint32_t i = 1; i < ntex; i++) if (tex[i].h) give_back(&tex[i], 1 + rnd() % 3);
  execPlacesMoveEvery(ex, !shrink);
  for (int k = 0; k < 6; k++) {
    look_all(0, 60000);
    look_all(1, 20000);
    if (write_first) for (uint32_t i = 1; i < ntex; i++) if (tex[i].h && rnd() % 3 == 0) { tex[i].version++; paint(&tex[i], tex[i].shown); convert(&tex[i], 1u << tex[i].shown, UPLOAD, 0); }
    for (int b = 0; b < 6; b++) { convert(&tex[0], b & 1 ? 1u << 2 : 1u << 6, b & 1 ? UPLOAD : QUEUE0, 0); usleep(500); }   // some on queue 0, some on queue 2
    look_all(0, 64);
    room(FLIGHTS - 2);
    execPlacesLook(ex);
  }
  drain();
  execPlacesMoveEvery(ex, 0);
  fewer_fillers(10);
}
// The game puts another texture, x, into the slot that showed `old`: until its conversions have run, its row shows what the slot showed.
// Meanwhile `old` is made anew. x's row is right first, on the compute queue; what still waits for `old` must not change it back.
// The change for `old` waits as long as conversions of it are queued: they come in two parts, x's between them.
static void other_slot(T *x, int again) {
  T *old = &tex[1];
  if (old->h) close_(old);
  settle(2);
  open_(old, 2);
  drain();
  look1(0, old, 2, 64);
  drain();
  execGate(ex, 1);
  const uint32_t was = x->shown;
  name(x, 1);
  const int way = again % 3, tween = again / 3 % 3;
  convert(x, from(x, 1) & ~from(x, was), (way + 1) % 3, 0);
  if (tween) look1(tween - 1, old, 2, 64);
  const int ok = execStageViewRowForUpload(ex, x->h, x->row[1], 1, old->row[2], 1, 0);
  SAID(x, "the slot of texture %u is its own now, %s", old->id, ok ? "row staged" : "not staged");
  if (!ok) stop("the row was not staged");
  x->shown = 1;
  name(old, 0);
  convert(old, 3, way, 1);
  for (int i = 0; i < 6; i++) { convert(&tex[2], 1u << (i + 3), (way + i) % 3, 0); if (tween) look1(tween - 1, old, 2, 64); }
  convert(old, 3, (way + 2) % 3, 2);
  old->shown = 0;
  execGate(ex, 0);
  look1(1, old, 2, 64);                                // staged rows that are ready change in this queue's ticket as well
  drain();
  look1(0, old, 0, 64);                                // and what waited for `old` in this one
  drain();
}
// The slot goes to a finer level of the same texture: until the conversions have run, the new row shows the old row's view. They come in
// two parts. The first makes the texture anew, always on queue 0. The second is large enough for hardware queue 2, and there no row is
// changed: the next ticket of queue 0 finds both the staged row and the change that waited for the conversions. In the end the row has
// to show its own view: a softer one is a failure here, once all is done, and told as lasting if a second look sees it too.
static uint32_t own_reached;                           // tries in which a staged row met the change, and the second part ran on queue 2
static void own_slot(T *x, int again) {
  const int way = again % 3, tween = again / 3 % 3;
  ExecLevelsStats a, b;
  ExecUpStats ua, ub;
  execLevelsStats(ex, &a); execUpStats(ex, &ua);
  const uint32_t was = x->shown, mask = from(x, 0) & ~from(x, was);
  execGate(ex, 1);
  look1(again & 1, x, was, 64);                        // the draw because of which the new row is staged
  name(x, 0);
  convert(x, mask, way, 1);
  if (tween) look1(tween - 1, x, was, 64);
  convert(x, mask, UPLOAD, 2);
  const int ok = execStageViewRowForUpload(ex, x->h, x->row[0], 1, x->row[was], 1, 0);
  SAID(x, "the slot goes from level %u to 0, %s", was, ok ? "row staged" : "not staged");
  if (!ok) stop("the row was not staged");
  staged++;
  x->shown = 0;
  execGate(ex, 0);
  drain();
  execLevelsStats(ex, &b); execUpStats(ex, &ub);
  const int met = b.staged_met != a.staged_met && ub.hw2_ok != ua.hw2_ok;
  own_reached += met;
  uint32_t soft[2];
  for (int i = 0; i < 2; i++) { const uint32_t n = softer; look1(0, x, 0, 64); drain(); soft[i] = softer - n; }
  if (getenv("FRAMES_TELL")) printf("  try %d, way %d, look between %d: staged met %llu, uploads on queue 2 %llu, softer %u then %u\n", again, way, tween, b.staged_met - a.staged_met, ub.hw2_ok - ua.hw2_ok, soft[0], soft[1]);
  if (soft[0] || soft[1]) { fails++; fprintf(stderr, "FAIL the slot shows the level before after all work, try %d%s\n", again, soft[1] ? ", for good" : ""); }
}
// A new texture is converted as a whole and read; behind the look, before the executor has come to any of it, the game writes a level
// again. The look has everything it needs. A row that waits for all queued conversions, also for those behind the look, shows it only
// the coarser levels, or in a staged row what the slot showed before. Both are failures here.
// again: the queue of the look, whether the slot was in use, and what comes behind the look: nothing (that has to be right), or a level.
static uint32_t behind_reached;                        // tries in which a conversion was queued behind the look before the look ran
static void behind_look(T *x, int again) {
  const uint32_t q = again & 1, slot = again >> 1 & 1, behind = again >> 2 & 1;
  T *old = &tex[1];
  if (x->h) close_(x);
  if (slot && !old->h) open_(old, 1);
  settle(2);
  execGate(ex, 1);
  open_(x, 1);                                         // made, named, all levels from 1 on converted
  if (slot && !execStageViewRowForUpload(ex, x->h, x->row[1], 1, old->row[1], 1, 0)) stop("the row was not staged");
  const uint32_t f = fails, before = looks_done, soft = softer;
  look1(q, x, 1, 64);
  if (behind) convert(x, 1u << 1, UPLOAD, 0);          // the same bytes: only its being queued matters
  behind_reached += behind && looks_done == before;
  execGate(ex, 0);
  drain();
  if (softer != soft) { fails++; fprintf(stderr, "FAIL the look did not see level 1, which was converted before it, try %d\n", again); }
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, slot %s, %s behind the look: %s\n", again, q, slot ? "in use" : "new", behind ? "a conversion" : "nothing", fails != f ? "WRONG" : "right");
}
// The game copies x's descriptor into a second slot, which showed `old`, while an upload of x is queued. Work handed over before reads x
// through the first slot, by the same row, and has to go on seeing x: rows belong to textures, not to slots.
// Work that runs was alone on the GPU 1 ms before the copy and has not ended 1 ms after it: only then a try counts.
static uint32_t use_long = 1u << 22;                   // how often such work reads; more if it ended too early
static uint32_t use_reached[2], use_staged;            // such tries, with work that ran and work that was queued; and those in which the row was staged
static void row_in_use(T *x, int again) {
  const uint32_t q = again & 1, waits = again >> 1 & 1;
  T *old = &tex[1];
  if (!old->h) { open_(old, 1); drain(); }
  drain();
  if (waits) execGate(ex, 1);                          // handed over, not encoded yet; else it runs
  const uint64_t committed = execCommitted(ex);
  Flight *f = look1(q, x, x->shown, waits ? 64 : use_long);
  int begun = waits;
  for (int i = 0; i < 20000 && !begun; i++) { usleep(50); begun = execCommitted(ex) > committed; }
  if (!waits) usleep(1000);
  convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);     // the same bytes: only its being queued matters
  const uint64_t mark = f->mark;
  const int wait = execTexUploadNeedsWait(ex, x->h);
  int ok = wait && execStageViewRowForUpload(ex, x->h, x->row[x->shown], 1, old->row[1], 1, 1);
  const uint32_t own = wait && !ok && own_on ? own_row(x, old->row[1], 0) : 0;
  ok |= own != 0;
  if (!waits) usleep(1000);
  const uint64_t at = slot_va((uint32_t)(f - flight)) + 8192;
  const uint64_t seen = *(volatile uint64_t *)guest(at, 8, MEM_R);
  memHostEnd(mem, at, 8);
  use_reached[waits] += begun && wait && seen != mark;
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, the older work %s: handed to the GPU before the copy %d, wait %d, staged %d, had ended %d\n", again, q, waits ? "is queued" : "runs", waits ? 0 : begun, wait, ok, seen == mark);
  if (!waits && seen == mark && use_long < 1u << 26) use_long *= 2;
  use_staged += ok != 0;
  SAID(x, "copied into the slot of texture %u, %s", old->id, ok ? "row staged" : wait ? "after waiting" : "at once");
  execGate(ex, 0);
  if (wait && !ok) (void)execWaitTexPublication(ex, x->h);
  const uint32_t of = x->row[x->shown];
  if (own) x->row[x->shown] = own;                     // this look reads the second slot
  look1(!q, x, x->shown, 64);                          // the second slot, after the copy: x as well
  x->row[x->shown] = of;
}
// The reasons for not staging, for [PUB_WHY]: x is staged over one texture and then asked for other slots.
static void reasons(T *x) {
  T *a = &tex[1], *b = &tex[2], *y = &tex[3];
  for (T *o = a; o <= y; o++) if (!o->h) open_(o, 1);
  drain();
  for (T *o = a; o <= y; o++) look1(0, o, o->shown, 64);   // a look takes the changes of rows that are due
  drain();
  execGate(ex, 1);
  convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);      // and no work reads x: what follows says its row is in no slot
  const uint32_t r = x->row[x->shown];
  const struct { T *of; uint32_t row, old; int want; } t[] = {
    {x, r, r, EXEC_NS_SAME_ROW}, {x, r, a->row[1], EXEC_NS_NONE}, {x, r, a->row[1], EXEC_NS_NONE}, {x, r, b->row[1], EXEC_NS_OTHER_OLD}, {x, r, 0, EXEC_NS_OTHER_EMPTY},
    {y, y->row[1], r, EXEC_NS_NONE}, {y, r, a->row[1], EXEC_NS_NEW_PARENT}};
  for (uint32_t i = 0; i < sizeof t / sizeof *t; i++) {
    const int ok = execStageViewRowForUpload(ex, t[i].of->h, t[i].row, 1, t[i].old, 1, 0);
    if (ok == (t[i].want == EXEC_NS_NONE) && t_exec_stage.why == t[i].want) continue;
    fails++;
    fprintf(stderr, "FAIL reason %u: staged %d, reason %u, not %d\n", i, ok, t_exec_stage.why, t[i].want);
  }
  look1(0, a, 1, 64);                                  // work in between: now a row cannot be staged over a staged one
  if (execStageViewRowForUpload(ex, b->h, b->row[1], 1, r, 1, 0) || t_exec_stage.why != EXEC_NS_OLD_STAGED) { fails++; fprintf(stderr, "FAIL staged over a staged row with work in between, reason %u\n", t_exec_stage.why); }
  execGate(ex, 0);
  drain();
}
// A new texture's row is staged twice, for two slots, and between the two the game hands work over that reads it: that work comes after the
// uploads and has to see x, not what the slots showed. The writer would be told no here (the row is in use); this asks as if it were in no
// slot, for what the engine itself does with a second staging. Another upload behind the look, so that the row still waits when the look runs.
static uint32_t twice_reached;                         // tries in which both stagings were done before the look ran
static void staged_twice(T *x, int again) {
  T *old = &tex[1];
  if (x->h) close_(x);
  if (!old->h) open_(old, 1);
  settle(2);
  look1(0, old, old->shown, 64);
  drain();
  execGate(ex, 1);
  open_(x, 1);
  const uint32_t before = looks_done;
  int ok = execStageViewRowForUpload(ex, x->h, x->row[1], 1, old->row[1], 1, 0);
  look1(again & 1, x, 1, 64);
  convert(x, 1u << 1, UPLOAD, 0);
  ok &= execStageViewRowForUpload(ex, x->h, x->row[1], 1, old->row[1], 1, 0);
  twice_reached += ok && looks_done == before;
  SAID(x, "staged twice over texture %u, %s", old->id, ok ? "done" : "refused");
  execGate(ex, 0);
}
// The game overwrites a slot that work handed over before still reads: D3D12 forbids it, and the engine keeps the old texture there all the
// same. A look's item is the slot: every thread takes the row's number out of the game's memory anew. As gfx_desc.c does: staged, else waited,
// then written. in_use: x's shared row is read by older work through another slot, so it cannot be staged; without rows of slots' own the wait
// ends with the upload, and then the older look sees x. FRAMES_OWN=1: the slot gets a row of its own, and nobody waits.
//   SLOT_FREE   x is in use nowhere
//   SLOT_USED   x is in use through another slot
//   SLOT_EMPTY  the same, and the slot held the empty view: the older look has to find nothing
//   SLOT_DRAW   as SLOT_USED, the older look and one of the later are indirect draws; every other time `old` is released at once
// Two planted faults, with which the older look has to fail. FRAMES_PLANT=bare: the slot gets x's shared row, nothing else is done.
// FRAMES_PLANT=late: the slot gets a row of its own that shows x at once, as if it had not been staged; for FRAMES_OWN=1 and x in use.
enum { SLOT_FREE, SLOT_USED, SLOT_EMPTY, SLOT_DRAW };
static uint32_t slot_reached[2];                       // tries in which the older work, running or queued, had not ended when the slot was written
static int slot_staged;                                // whether the last slot_read staged a row
static void need_drawer(void) {
  if (drawer) return;
  char why[160] = "";
  NSData *vs = [NSData dataWithContentsOfFile:[beside stringByAppendingPathComponent:@"tm_frames_v.metallib"]], *fs = [NSData dataWithContentsOfFile:[beside stringByAppendingPathComponent:@"tm_frames_f.metallib"]];
  if (!vs || !fs) stop("no tm_frames_v.metallib or tm_frames_f.metallib beside the program");
  drawer = execPipeline(ex, &(ExecPipelineDesc){.geometry_lib = vs.bytes, .geometry_bytes = vs.length, .pixel_lib = fs.bytes, .pixel_bytes = fs.length, .samples = 1}, why);
  if (!drawer) stop(why);
}
static void slot_read(T *x, int again, int how) {
  const int waits = again >> 1 & 1, in_use = how != SLOT_FREE, empty = how == SLOT_EMPTY, draws = how == SLOT_DRAW;
  const uint32_t q = draws ? 0 : again & 1;
  const char *plant = getenv("FRAMES_PLANT");
  const int bare = plant && !strcmp(plant, "bare"), late = plant && !strcmp(plant, "late");
  if (plant && *plant && !bare && !late) stop("FRAMES_PLANT is bare or late");
  if (late && (!own_on || !in_use)) stop("FRAMES_PLANT=late needs FRAMES_OWN=1 and an order with the new texture in use");
  if (draws) need_drawer();
  T *old = &tex[1];
  if (!old->h) open_(old, 1);
  drain();
  while (x->nown) execRowReleaseAfterQueued(ex, x->own[--x->nown]);
  look1(0, old, old->shown, 64); look1(0, x, x->shown, 64);   // takes the changes of rows that are due
  drain();
  const uint64_t shown = execArrivalEpoch(ex) + 1;
  if (waits) execGate(ex, 1);
  const uint64_t committed = execCommitted(ex);
  T *had = empty ? x : old;                            // with the empty view the item's texture is only a name
  look_draws = draws; look_nothing = empty;
  Flight *f = look1(q, had, had->shown, waits ? 64 : use_long);
  look_draws = look_nothing = 0;
  f->older = 1 + (uint32_t)waits;
  if (in_use) look1(q, x, x->shown, 64);
  int begun = waits;
  for (int i = 0; i < 20000 && !begun; i++) { usleep(50); begun = execCommitted(ex) > committed; }
  if (!waits) usleep(1000);
  if (x->s->bc1 == PLAIN) convert(x, 1, UPLOAD, 3);    // a part of a tile: written by our conversion itself
  else convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);
  const uint64_t mark = f->mark, slot = slot_va((uint32_t)(f - flight));
  const uint32_t was = empty ? 0 : old->row[old->shown];
  const int wait = !bare && execTexUploadNeedsWait(ex, x->h);
  int ok = wait && !late && execStageViewRowForUpload(ex, x->h, x->row[x->shown], 1, was, was != 0, in_use ? shown : 0);
  const uint32_t own = wait && !ok && own_on ? own_row(x, was, late) : 0, to = own ? own : x->row[x->shown];
  ok |= own != 0;
  slot_staged = ok;
  if (waits && wait && !ok) execGate(ex, 0);
  if (wait && !ok) (void)execWaitTexPublication(ex, x->h);
  if (!ok && x->s->bc1 == PLAIN) drain();              // only whether it is staged matters here; the older look would see x
  ((Item *)guest(slot, sizeof(Item), MEM_W))->row = to;
  memHostEnd(mem, slot, sizeof(Item));
  usleep(waits ? 0 : 1000);
  const uint64_t seen = *(volatile uint64_t *)guest(slot + 8192, 8, MEM_R);
  memHostEnd(mem, slot + 8192, 8);
  slot_reached[waits] += begun && seen != mark && (bare || wait) && (bare || ok == (!in_use || own_on));
  if (!waits && seen == mark && use_long < 1u << 26) use_long *= 2;
  SAID(had, "a slot goes to texture %u, %s", x->id, bare ? "nothing else done" : late ? "its own row shows it at once" : ok ? "row staged" : wait ? "after waiting" : "at once");
  if (draws && again >> 2 & 1) close_(old);
  execGate(ex, 0);
  const uint32_t of = x->row[x->shown];
  for (int k = 0; k < 2; k++) {                        // handed over behind the write: x, through this slot and through the others
    x->row[x->shown] = to;
    look_draws = draws && !k;
    look1(k ? !q : q, x, x->shown, 64);
    look_draws = 0;
    x->row[x->shown] = of;
    look1(k ? !q : q, x, x->shown, 64);
  }
}
// A texture without blocks is written by our conversions themselves from the third part on, and then can be written; it is still staged
// (execStageOwnWrites). One that the game can write too is not, and its slot waits. by_game: 0 nobody but us, 1 there is a writable view,
// 2 a resource that the game may write lies on the same storage.
static T plain[4];                                     // the last one: staged_early
static uint32_t plain_n[3], plain_bad;
static uint64_t plain_let(int written) { ExecLevelsStats s; execLevelsStats(ex, &s); return written ? s.ours_written : s.ours_let; }
static void plain_slot(int again, int by_game) {
  T *x = &plain[by_game];
  if (!x->h) {
    open_(x, 0);
    for (int i = 0; i < 12 && !(execTextureUsage(x->h) & MTLTextureUsageShaderWrite); i++) { convert(x, 1, QUEUE0, 3); drain(); }   // whole tiles do not count
    if (!(execTextureUsage(x->h) & MTLTextureUsageShaderWrite)) stop("our conversions did not ask to write the texture");
    if (by_game == 1 && (next_row >= VIEW_ROWS || !execViewRow(ex, next_row++, 1, x->h, x->h, 0, 0))) stop("no writable row");
    if (by_game == 2) execTextureGameWrites(ex, x->h);
  }
  const uint64_t let = plain_let(0), late = plain_let(1);
  slot_read(x, again, by_game || !(again >> 2 & 1) ? SLOT_FREE : SLOT_USED);
  const int is = plain_let(0) != let, want = !by_game && own_on;
  plain_n[by_game] += is == want && slot_staged == want;
  if (is != want || slot_staged != want || plain_let(1) != late) { fails++; plain_bad++; }
}
// Texture x is in a slot already, with all its levels, and they are all written again; at the same moment it goes into a second slot,
// which showed `old` and which older work still reads. The second slot gets a row of its own, as gfx_desc.c does it: new, so in no work's
// hands, it shows `old` until the GPU changes it. Nobody waits on the CPU, so all is right only if the GPU's queues wait for each other.
// Not a finer level: that makes the Metal texture anew, always on queue 0, and rows that then are due wait for the uploads by themselves.
//   moved = 0  An early upload out of DirectStorage, or a plain one. The uploads' queue stands still: work behind the slot's write must not
//              end.
//   moved = 1  x's pages come back from another texture just before the upload. Queue 0, where that is done, stands still: the upload must
//              not end. Else it reads the other texture's bytes.
//   moved = 2  x's pages go to another texture just behind the upload. The uploads' queue stands still: the change of the pages must not
//              end.
// When the older work runs, the row is staged only when Metal has got all that. A row that is staged before is changed at the end of the
// upload's own ticket, which then waits for all queues and is waited for by all (flush_staged_view_patches): no missing wait would show.
// frames_mutant.py takes the wait in question out of the engine; then each has to fail.
// x has another number the second time: what it held before is wrong content.
static uint32_t first_page, second_reached[2];        // tries, the older work running or queued, that had everything the order needs
static void pages_of(const T *at, const T *to) {       // the GPU finds the bytes of `to` where those of `at` were
  const uint32_t n = (uint32_t)((at->s->l.bytes + MEM_PAGE - 1) / MEM_PAGE);
  struct { ExecStream s; ExecOp op; ExecMap mp; uint32_t page[]; } *m = calloc(1, sizeof *m + n * sizeof(uint32_t));
  if (!m) stop("no memory");
  m->op = (ExecOp){EXEC_OP_MAP, 0};
  m->mp = (ExecMap){.va = at->va, .pages = n};
  for (uint32_t i = 0; i < n; i++) m->page[i] = first_page + (uint32_t)((to->va - io) / MEM_PAGE) + i;
  m->s = (ExecStream){.nops = 1, .ops = &m->op, .nmaps = 1, .maps = &m->mp, .npage_list = n, .page_list = m->page, .done = free_stream};
  submit(0, &m->s);
}
static int ended(uint64_t at, uint64_t mark) {         // whether the look with this mark has; its slot may hold a later one's by now
  const uint64_t v = *(volatile uint64_t *)guest(at, 8, MEM_R);
  memHostEnd(mem, at, 8);
  return v >= mark;
}
static void second_slot(T *x, int again, int moved) {
  const uint32_t waits = again >> 1 & 1, q = again & 1, stands = moved == 1 ? 0 : 2;
  T *old = &tex[1], *y = &tex[2];
  if (x->s != y->s) stop("two textures of one shape are needed");
  if (!hw_queue[0] || !hw_queue[1] || !hw_queue[2]) stop("the engine's three queues were not found; is XNATIVE_ASYNC_COMPUTE=0?");
  if (!old->h) open_(old, 1);
  close_(x); settle(2);
  open_(x, 0);
  drain();
  look1(0, old, old->shown, 64);                       // takes the changes of rows that are due
  drain();
  x->id ^= 64;
  for (uint32_t m = 0; m < x->s->levels; m++) paint(x, m);
  if (moved == 1) pages_of(x, y);
  drain();
  if (waits) execGate(ex, 1);
  hold(stands);
  const uint64_t uploads = *hw_last[2], older = *hw_last[q];
  Flight *f = look1(q, old, old->shown, waits ? 64 : use_long);
  int all = waits || given(q, older), probed = 0;
  if (!waits) usleep(1000);
  const uint64_t mark = f->mark, at = slot_va((uint32_t)(f - flight)) + 8192;
  if (moved == 1) pages_of(x, x);
  convert(x, from(x, 0), again >> 2 & 1 ? UPLOAD : EARLY, 0);
  if (!waits) all &= given(2, uploads);
  if (moved == 2) {
    const uint64_t edits = *hw_last[0];
    pages_of(x, y);
    if (!waits && given(0, edits)) { pass(0); probed = 1; }
  }
  const uint32_t row = next_row++;
  if (next_row >= VIEW_ROWS || !execViewRow(ex, row, 1, x->h, 0, 0, 0)) stop("no row");
  execPromoteDsEarlyForTex(ex, x->h);                  // as slot_asks; not the boost: the upload has to stay an early one
  const int wait = execTexUploadNeedsWait(ex, x->h), ok = wait && execStageViewRowForUpload(ex, x->h, row, 1, old->row[old->shown], 1, 0);
  execRowReleaseAfterQueued(ex, x->row[0]);
  x->row[0] = row; x->shown = 0;
  SAID(x, "into the slot of texture %u with a row of its own, %s", old->id, ok ? "staged" : "NOT staged");
  const int open = !ended(at, mark);
  if (!waits && !open && use_long < 1u << 26) use_long *= 2;
  const uint32_t soft = softer;
  uint64_t mark_of[2], at_of[2];
  for (uint32_t k = 0; k < 2; k++) {
    const Flight *l = look1(k ? !q : q, x, 0, 4096);
    mark_of[k] = l->mark; at_of[k] = slot_va((uint32_t)(l - flight)) + 8192;
  }
  execGate(ex, 0);
  // The older work ends, unless it is on the queue that stands; then what has to wait gets 10 ms in which it could end.
  for (int i = 0; i < (moved == 1 ? 4000 : 40000) && !ended(at, mark); i++) usleep(50);
  all &= given(2, uploads);                            // it did run on the uploads' queue
  usleep(5000);                                        // Metal has got all of it by then
  if (moved == 1) { pass(2); probed = 1; }
  usleep(10000);
  const int early = probed && passed.signaledValue >= passes, looks = moved == 1 ? 0 : ended(at_of[0], mark_of[0]) + ended(at_of[1], mark_of[1]);
  const int stood = held.signaledValue < held_to;
  let_go();
  drain();
  second_reached[waits] += all && ok && open && stood && (probed || !moved || waits);
  if (stood && early) { fails++; fprintf(stderr, "FAIL %s, try %d\n", moved == 1 ? "the upload did not wait for the pages" : "the pages did not wait for the upload", again); }
  if (stood && looks) { fails++; fprintf(stderr, "FAIL %d looks behind the slot's write did not wait for the upload, try %d\n", looks, again); }
  if (softer != soft) { fails++; fprintf(stderr, "FAIL work behind the slot's write did not see the new levels, try %d\n", again); }
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, the older work %s: staged %d, had not ended %d, all given to Metal %d, queue %u stood %d, asked %d, went by %d, looks that ended %d\n", again, q, waits ? "is queued" : "runs", ok, open, all, stands, stood, probed, early, looks);
  if (moved == 2) { pages_of(x, x); drain(); }
}
// The game writes the slot twice before it hands anything over: texture b goes in, staged, and then x. Older work has to find what was there before b.
//   how 0: that was a texture; 1: the empty view; 2: work is handed over between the two writes, and wants b: then nothing may be staged over
//   b's row, one slot cannot show both. Conversions are held back while the slot is written, so that b's row is still staged.
// FRAMES_PLANT=late: x's row shows x at once.
static uint32_t twice_written[2];                      // tries in which the older work, running or queued, had not ended when x went in
static void written_twice(T *x, int again, int how) {
  const int waits = again >> 1 & 1, empty = how == 1, late = getenv("FRAMES_PLANT") && !strcmp(getenv("FRAMES_PLANT"), "late");
  const uint32_t q = again & 1;
  T *old = &tex[1], *b = &tex[2];
  for (T *o = old; o <= b; o++) if (!o->h) open_(o, 1);
  if (x->s->bc1 == PLAIN || b->s->bc1 == PLAIN) stop("a texture with blocks is needed");
  drain();
  while (x->nown) execRowReleaseAfterQueued(ex, x->own[--x->nown]);
  look1(0, old, old->shown, 64); look1(0, b, b->shown, 64); look1(0, x, x->shown, 64);   // takes the changes of rows that are due
  drain();
  if (waits) execGate(ex, 1);
  const uint64_t committed = execCommitted(ex);
  T *had = empty ? x : old;
  look_nothing = empty;
  Flight *f = look1(q, had, had->shown, waits ? 64 : use_long), *g = NULL;
  look_nothing = 0;
  f->older = 1 + (uint32_t)waits;
  int begun = waits;
  for (int i = 0; i < 20000 && !begun; i++) { usleep(50); begun = execCommitted(ex) > committed; }
  if (!waits) usleep(1000);
  execGate(ex, 1);
  convert(b, 1u << (b->s->levels - 1), UPLOAD, 0);
  const uint64_t mark = f->mark, slot = slot_va((uint32_t)(f - flight));
  const uint32_t was = empty ? 0 : old->row[old->shown], of = x->row[x->shown];
  const int first = execTexUploadNeedsWait(ex, b->h) && execStageViewRowForUpload(ex, b->h, b->row[b->shown], 1, was, was != 0, 0);
  ((Item *)guest(slot, sizeof(Item), MEM_W))->row = b->row[b->shown];
  memHostEnd(mem, slot, sizeof(Item));
  if (how == 2) { g = look1(!q, b, b->shown, 64); g->older = 2; }
  convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);
  uint32_t to = of;
  int ok;
  if (own_on || late) { to = own_row(x, b->row[b->shown], late); ok = to != 0; }
  else ok = execStageViewRowForUpload(ex, x->h, of, 1, b->row[b->shown], 1, 0);
  if (!to) to = of;
  if (first && !late && ok != (how != 2)) { fails++; fprintf(stderr, "FAIL %s: staged %d over a staged row, reason %u\n", how == 2 ? "work in between" : "no work in between", ok, t_exec_stage.why); }
  if (!ok) { execGate(ex, 0); drain(); }               // as the game's thread waits
  for (int i = 0; i < 1 + (g != NULL); i++) {
    const uint64_t at = i ? slot_va((uint32_t)(g - flight)) : slot;
    ((Item *)guest(at, sizeof(Item), MEM_W))->row = to;
    memHostEnd(mem, at, sizeof(Item));
  }
  const uint64_t seen = *(volatile uint64_t *)guest(slot + 8192, 8, MEM_R);
  memHostEnd(mem, slot + 8192, 8);
  twice_written[waits] += begun && first && (how == 2 ? !ok : ok && seen != mark);
  if (!waits && seen == mark && how != 2 && use_long < 1u << 26) use_long *= 2;
  SAID(x, "into the slot behind texture %u, %s", b->id, ok ? "staged" : "after waiting");
  execGate(ex, 0);
  for (int k = 0; k < 2; k++) {
    x->row[x->shown] = to;
    look1(k ? !q : q, x, x->shown, 64);
    x->row[x->shown] = of;
    look1(k ? !q : q, x, x->shown, 64);
    look1(k ? !q : q, b, b->shown, 64);
  }
}
// As written_twice with work in between, but both writes name the same texture y: first row O, then row N, another view of it. W1 is older than both
// and has to find `old`, W2 lies between them and wants y, no softer than O gives it. N can change together with O, then nobody waits
// (xn_same_staged.h). kind, again / 8:
// FINER N begins one level before O, y has all levels: no wait
// GROWS the same, but the finer level is named and converted only behind W2, and y is made anew for it: no wait
// SAME_VIEW y always has all levels, and N is the slot's own row of O's view: no wait
// COARSER N begins one level behind O: has to wait, else W2 gets softer levels
// UNFILLED y always has all levels, N begins one before O, and that one is converted when W2 has ended: has to wait, else W2 finds it empty
// again: 1 W1's queue, 2 W1 is queued (else it runs), 4 W2's queue. W1 on queue 1:
// queued it waits there for a fence of the game, signalled when the slot was written; the gate is still shut, so W1 is taken before W2
// running the compute queue stands still until everything is with Metal: a change that did not wait for that queue would come before W1
// fenced: an order of its own, W1 always waits for the fence on queue 1. In half the tries the fence comes before the second write, and W1 has to
// find `old`. In the others it comes only when W2 has ended: then W1 can't have run before the slot was written, on a console neither, and what
// the game's order gives it is y. W1 has to find one of the two, whole and no softer than O. A single write does the same: written_once.
// Planted: FRAMES_PLANT=late: N shows y at once (W1). frames_mutant.py now, levels, whole (W2).
enum { FINER, GROWS, SAME_VIEW, COARSER, UNFILLED, KINDS };
static uint32_t same_skipped[KINDS][2], same_waited[KINDS], same_tries[KINDS];   // skipped: no wait, and W1 (running, queued) and W2 had not ended when N went in
static uint32_t same_w2_stood;                         // UNFILLED without a wait: W2 ended before the level was converted
static void slot_rows(uint64_t at, uint32_t n, uint32_t row) {
  Item *i = guest(at, n * sizeof *i, MEM_W);
  for (uint32_t k = 0; k < n; k++) i[k].row = row;
  memHostEnd(mem, at, n * sizeof *i);
}
static void same_twice(T *y, int again, int fenced) {
  static uint64_t cell, value;
  static ExecFence *fence;
  if (!fence && !(fence = execFence(ex, &cell))) stop("no fence");
  if (!hw_queue[1]) stop("the engine's queues were not found; is XNATIVE_ASYNC_COMPUTE=0?");
  const int late = fenced && again & 1;
  const uint32_t q = fenced ? 1 : again & 1, waits = fenced ? 1 : again >> 1 & 1, q2 = fenced ? 0 : again >> 2 & 1, kind = (uint32_t)again / (fenced ? 2 : 8) % KINDS;
  const uint32_t o = kind == SAME_VIEW ? 0 : 1, n = kind == COARSER ? 2 : 0, stands = !waits && q == 1;
  const int want = kind != COARSER && kind != UNFILLED, plant = planted("late");
  T *old = &tex[1];
  if (!old->h) open_(old, 1);
  close_(y);
  settle(2);
  whole = kind == SAME_VIEW || kind == UNFILLED;
  open_(y, kind == GROWS || kind == UNFILLED ? 1 : 0);
  whole = 0;
  drain();
  look1(0, old, old->shown, 64); look1(0, y, y->shown, 64);   // takes the changes of rows that are due
  drain();
  const uint64_t before = *hw_last[q];
  if (waits) execGate(ex, 1);
  if (stands) hold(1);
  if (waits && q) execWait(ex, 1, fence, ++value);
  Flight *f = fenced ? look(q, 2, (T *[]){old, y}, (uint32_t[]){old->shown, o}, 64) : look1(q, old, old->shown, waits || stands ? 64 : use_long);
  f->older = 1 + waits;
  if (fenced) { f->either = 1 + (uint32_t)late; f->strict = 1 + MIN(n, o); }
  const uint64_t mark = f->mark, slot = slot_va((uint32_t)(f - flight));
  if (fenced) slot_rows(slot, 2, old->row[old->shown]);
  int all = waits || given(q, before);
  if (!waits) usleep(1000);
  execGate(ex, 1);
  convert(y, 1u << (y->s->levels - 1), UPLOAD, 0);
  const int first = execTexUploadNeedsWait(ex, y->h) && execStageViewRowForUpload(ex, y->h, y->row[o], 1, old->row[old->shown], 1, 0);
  slot_rows(slot, 1 + (uint32_t)fenced, y->row[o]);
  if (fenced && !late) execFenceSet(fence, value);
  Flight *g = look1(q2, y, o, 4096);
  g->older = 3; g->strict = 1 + MIN(n, o);
  const uint64_t mark2 = g->mark, slot2 = slot_va((uint32_t)(g - flight));
  const uint32_t w1 = wrong_looks[1] + wrong_looks[2], w2 = wrong_looks[3], w3 = wrong_looks[0];
  if (kind == GROWS) { name(y, 0); convert(y, 1, again >> 1 & 1 ? REVIVE : UPLOAD, 0); }
  else convert(y, 1u << (y->s->levels - 1), UPLOAD, 0);
  y->shown = n;
  uint32_t to = y->row[n];
  int ok;
  if (own_on || kind == SAME_VIEW || plant) { to = own_row(y, y->row[o], plant); ok = to != 0; }
  else ok = execStageViewRowForUpload(ex, y->h, to, 1, y->row[o], 1, 0);
  if (!to) to = y->row[n];
  same_tries[kind]++;
  if (first && !plant && ok != want) { fails++; fprintf(stderr, "FAIL kind %u: %s, reason %u, try %d\n", kind, ok ? "no wait, and there has to be one" : "a wait that is not needed", t_exec_stage.why, again); }
  if (!ok) { execFenceSet(fence, value); execGate(ex, 0); let_go(); drain(); }   // as the game's thread waits
  const int open = !ended(slot + 8192, mark) && !ended(slot2 + 8192, mark2);
  slot_rows(slot, 1 + (uint32_t)fenced, to); slot_rows(slot2, 1, to);
  all &= first && open;
  if (ok) same_skipped[kind][waits] += (uint32_t)all; else same_waited[kind]++;
  if (!open && ok && !waits && use_long < 1u << 26) use_long *= 2;
  SAID(y, "its row from level %u goes into the slot over the one from %u, %s", n, o, ok ? "no wait" : "after waiting");
  if (!late) execFenceSet(fence, value);
  execGate(ex, 0);
  if (stands) { usleep(5000); let_go(); }              // Metal has got all of it by then
  if (kind == UNFILLED || late) {
    for (int i = 0; i < 20000 && !ended(slot2 + 8192, mark2); i++) usleep(50);
    same_w2_stood += ok && ended(slot2 + 8192, mark2);
    execFenceSet(fence, value);
  }
  if (kind == UNFILLED) { drain(); name(y, 0); convert(y, 1, UPLOAD, 0); }
  for (uint32_t k = 0; k < 2; k++) {                   // handed over behind the write: through this slot, and through others by both rows
    const uint32_t of = y->row[n];
    y->row[n] = to;
    look1(k ? !q : q, y, n, 64);
    y->row[n] = of;
    look1(k ? !q : q, y, n, 64);
    look1(k ? !q : q, y, o, 64);
  }
  drain();
  const uint32_t soft = softer;
  const uint32_t of = y->row[n];
  y->row[n] = to; look1(0, y, n, 64); y->row[n] = of;
  drain();
  if (softer != soft) { fails++; fprintf(stderr, "FAIL kind %u: the slot shows a softer level after all work, try %d\n", kind, again); }
  if (getenv("FRAMES_TELL")) printf("  try %d, kind %u, W1 on queue %u %s, W2 on queue %u: %s, counts %d; wrong: W1 %u, W2 %u, others %u\n", again, kind, q, waits ? "queued" : "runs", q2, ok ? "no wait" : "waited", all, wrong_looks[1] + wrong_looks[2] - w1, wrong_looks[3] - w2, wrong_looks[0] - w3);
}
// The slot is written once. W1 on queue 1 waits for a fence of the game; the slot goes from `old` to y (row staged); W2 on queue 0 reads it and
// takes the change of the row along. Every other try:
//   the fence is signalled before W2 may run: W1 is taken first and has to find `old`
//   it is signalled only when W2 has ended: W1 can't have run before the slot was written, on a console neither, so y is what the game's order
//   gives. W1 has to find one of the two, whole; which one is printed. Keeping `old` for it would show W2 `old`, or let W2 wait for W1 for good.
static uint32_t once_reached[2];
static void written_once(T *y, int again) {
  static uint64_t cell, value;
  static ExecFence *fence;
  if (!fence && !(fence = execFence(ex, &cell))) stop("no fence");
  const int late = again & 1;
  T *old = &tex[1];
  if (!old->h) open_(old, 1);
  close_(y);
  settle(2);
  open_(y, 0);
  drain();
  look1(0, old, old->shown, 64); look1(0, y, y->shown, 64);
  drain();
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  execGate(ex, 1);
  execWait(ex, 1, fence, ++value);
  Flight *f = look(1, 2, (T *[]){old, y}, (uint32_t[]){old->shown, 0}, 64);
  f->either = 1 + (uint32_t)late; f->strict = 1;
  const uint64_t slot = slot_va((uint32_t)(f - flight)), mark = f->mark;
  slot_rows(slot, 2, old->row[old->shown]);
  convert(y, 1u << (y->s->levels - 1), UPLOAD, 0);
  const int ok = execTexUploadNeedsWait(ex, y->h) && execStageViewRowForUpload(ex, y->h, y->row[0], 1, old->row[old->shown], 1, 0);
  if (ok) slot_rows(slot, 2, y->row[0]);
  Flight *g = look1(0, y, 0, 4096);
  g->older = 3; g->strict = 1;
  const uint64_t mark2 = g->mark, slot2 = slot_va((uint32_t)(g - flight));
  if (!late) execFenceSet(fence, value);
  execGate(ex, 0);
  if (late) {
    for (int i = 0; i < 20000 && !ended(slot2 + 8192, mark2); i++) usleep(50);
    once_reached[1] += ok && ended(slot2 + 8192, mark2) && !ended(slot + 8192, mark);
    execFenceSet(fence, value);
  } else once_reached[0] += (uint32_t)ok;
  drain();
  execLevelsStats(ex, &b);
  if (g_xn_levels_check && ok && (b.past_older != a.past_older) != late) { fails++; fprintf(stderr, "FAIL try %d: counted %llu rows changed before older work was encoded\n", again, b.past_older - a.past_older); }
}
// The new texture x is staged for the slot over `old`, and x itself changes before the row may: it gets its storage, or is made anew so that our
// conversions can write it. Older work reads the slot meanwhile and has to find `old`; later work has to find x. x is not kept by level: rows of
// those are changed elsewhere (rows_build_locked). In every other four tries the slot's row has channels of its own, whose view is made anew together
// with the texture. ONE x has no storage yet, one upload PARTS the same, two uploads: the first goes ahead, a look at another slot lies between them,
// and a part is missing until the second BACK x had storage and gave it back, one upload USAGE x has storage; a conversion on queue 0 asks to write
// it, an upload is queued behind it REVIVED as ONE, by the way that goes ahead of queued draws In half the tries the older work runs, on queue 0 or
// the compute queue; in the others it is queued. frames_mutant.py staged takes the first rule out of the engine (a staged row is left alone), revive
// the second (it is not changed while older work is queued). ONE and BACK stay right without the rules: they say only that these break nothing.
enum { ONE, PARTS, BACK, USAGE, REVIVED };
static uint32_t early_reached[2];
static void staged_early(int again, int how) {
  const uint32_t waits = again >> 1 & 1, q = again & 1, can_write = MTLTextureUsageShaderWrite;
  T *x = &plain[3], *old = &tex[1];
  if (!old->h) open_(old, 1);
  if (x->h) close_(x);
  settle(2);
  x->swapped = again >> 2 & 1;
  x->version++;
  for (uint32_t m = 0; m < x->s->levels; m++) paint(x, m);
  open_rows(x);
  x->shown = 0;
  if (how == BACK || how == USAGE) { convert(x, from(x, 0), UPLOAD, 0); drain(); }
  const uint32_t direct = __atomic_load_n(&g_xn_tm_direct_ask, __ATOMIC_RELAXED);   // read when a conversion is encoded
  if (how == USAGE) {                                  // written directly, the conversions would not ask to write the texture itself
    __atomic_store_n(&g_xn_tm_direct_ask, 0u, __ATOMIC_RELAXED);
    for (int i = 0; i < 2; i++) { convert(x, 1, QUEUE0, 3); drain(); }   // the third asks
    if (execTextureUsage(x->h) & can_write) stop("our conversions asked to write the texture too early");
  }
  look1(0, old, old->shown, 64);                       // takes the changes of rows that are due
  drain();
  if (how == BACK && !execStorageRelease(ex, x->h)) stop("the texture did not give its storage back");
  const uint32_t row = next_row++;                     // no work knows it
  if (next_row >= VIEW_ROWS || !execViewRow(ex, row, 1, x->h, 0, 0, x->swapped ? 5 | 4 << 3 | 6 << 6 | 7 << 9 : 0)) stop("no row");
  execRowReleaseAfterQueued(ex, x->row[0]);
  x->row[0] = row;
  if (waits) execGate(ex, 1);
  const uint64_t committed = execCommitted(ex);
  Flight *f = look1(q, old, old->shown, waits ? 64 : use_long);
  f->older = 1 + waits;
  int begun = (int)waits;
  for (int i = 0; i < 20000 && !begun; i++) { usleep(50); begun = execCommitted(ex) > committed; }
  if (!waits) { usleep(1000); execGate(ex, 1); }
  const uint64_t mark = f->mark, at = slot_va((uint32_t)(f - flight));
  const int lazy = execTextureIsLazy(x->h);
  if (how == PARTS) { convert(x, 1, REVIVE, 1); look1(!q, old, old->shown, 64); }
  if (how == USAGE) convert(x, 1, QUEUE0, 3);
  convert(x, from(x, 0), how == REVIVED ? REVIVE : UPLOAD, 0);
  const int ok = execTexUploadNeedsWait(ex, x->h) && execStageViewRowForUpload(ex, x->h, row, 1, old->row[old->shown], 1, 0);
  if (ok) { ((Item *)guest(at, sizeof(Item), MEM_W))->row = row; memHostEnd(mem, at, sizeof(Item)); }
  SAID(old, "a slot goes to texture %u, %s", x->id, ok ? "row staged" : "NOT staged");
  usleep(1000);
  int all = begun && ok && !ended(at + 8192, mark) && lazy == (how != USAGE);
  const uint64_t given_to = execCommitted(ex);
  execGate(ex, 0);
  if (!waits) {                                        // it has to run on while the uploads are given to Metal and for a while behind that
    for (int i = 0; i < 20000 && execCommitted(ex) <= given_to; i++) usleep(50);
    usleep(3000);
    const int open = !ended(at + 8192, mark);
    all &= open;
    if (!open && use_long < 1u << 26) use_long *= 2;
  }
  for (uint32_t k = 0; k < 2; k++) look1(k ? !q : q, x, 0, 64);   // handed over behind the write
  drain();
  __atomic_store_n(&g_xn_tm_direct_ask, direct, __ATOMIC_RELAXED);
  if (how == USAGE) all &= (execTextureUsage(x->h) & can_write) != 0;
  early_reached[waits] += (uint32_t)all;
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, the older work %s: staged %d, had no storage %d, counts %d\n", again, q, waits ? "is queued" : "runs", ok, lazy, all);
}
// A new texture is converted as a whole and read, and the game releases it and its rows before the executor has come to any of it. The
// release waits for the look, so the rows have to show the conversions until then. again: the look's queue, more than 64 jobs or not,
// a texture that always has all its levels, what stands still for a while: nothing, the uploads, or
// queue 0, which changes the rows; from 24 on the conversions have all ended before the look, and only the change of the rows still waits.
static uint32_t released_reached;
static void released(T *x, int again) {
  const uint32_t q = again & 1, many = again >> 1 & 1;
  T *y = &tex[many ? 16 : 1];
  if (y->h) close_(y);
  settle(3);
  const uint32_t f = fails, before = looks_done, soft = softer;
  whole = again >> 2 & 1;
  if (again / 24 & 1) { open_(y, 0); drain(); }
  execGate(ex, 1);
  if (!y->h) open_(y, 0);
  look1(q, y, 0, 64);
  close_(y);
  released_reached += looks_done == before;
  if (again / 8 % 3) hold(again / 8 % 3 == 1 ? 2 : 0);
  execGate(ex, 0);
  if (again / 8 % 3) { usleep(20000); let_go(); }
  drain();
  if (softer != soft && fails == f) { fails++; fprintf(stderr, "FAIL the look did not see level 0, which was converted before it, try %d\n", again); }
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, %s jobs%s, %s: %s\n", again, q, many ? "many" : "few", again / 24 & 1 ? ", ended before" : "", whole ? "always all levels" : "by level", fails != f ? "WRONG" : "right");
  whole = 0;
  (void)x;
}
// An early upload is with Metal and has not ended, and nothing older reads the slot: it goes to the finer level at once, and the look behind it
// has to wait on the GPU. The texture has storage for all its levels from the start, else the upload would make it anew on queue 0.
// again: the look's queue, and what was before: nothing, a look on queue 1 that has ended, or a finer level whose row was staged.
static uint32_t early_overtaken;                       // looks that ended while the upload stood still
static void early_running(int again) {
  T *y = &tex[1];
  const uint32_t q = again & 1, before = again / 2 % 3;
  if (!hw_queue[2]) stop("the engine's queues were not found; is XNATIVE_ASYNC_COMPUTE=0?");
  if (y->h) close_(y);
  settle(3);
  whole = 1;
  open_(y, before == 2 ? 3 : 2);
  whole = 0;
  drain();
  look1(0, y, y->shown, 64);
  drain();
  if (before == 1) { look1(1, y, y->shown, 64); drain(); }
  if (before == 2) {
    execGate(ex, 1);
    look1(1, y, y->shown, 64);
    finer(y, 2, UPLOAD, 0, NULL, 0);
    execGate(ex, 0);
    look1(0, y, 2, 64);
    drain();
  }
  const uint32_t n = early_with_metal, f0 = fails;
  finer(y, 0, EARLY, 0, NULL, 1);
  const Flight *f = look1(q, y, 0, 64);
  const uint64_t mark = f->mark, at = slot_va((uint32_t)(f - flight)) + 8192;
  usleep(20000);
  const int over_it = ended(at, mark);
  early_overtaken += (uint32_t)over_it;
  let_go();
  drain();
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, before %u: the upload was with Metal and stood %u, the look overtook it %d, %s\n", again, q, before, early_with_metal - n, over_it, fails != f0 ? "WRONG" : "right");
}
// The rows of a released texture change in a ticket behind the last one that the release waited for. The row's number is free only when
// that ticket has ended too: else it would write into the row of the texture that has the number by then.
static uint32_t taken_reached;
static void row_taken(int again) {
  T *y = &tex[1], *z = &tex[2], *o = &tex[3];
  if (!hw_queue[0] || !hw_queue[2]) stop("the engine's queues were not found; is XNATIVE_ASYNC_COMPUTE=0?");
  if (y->h) close_(y);
  if (!z->h) open_(z, 0);
  if (!o->h) open_(o, 0);
  settle(3);
  look1(0, z, z->shown, 64); look1(0, o, o->shown, 64);
  drain();
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  const uint64_t uploads = *hw_last[2], draws = *hw_last[0];
  hold(2);
  const uint64_t first = held_to;
  open_(y, 0);
  const int up = given(2, uploads);                    // its ticket is with Metal, and stands
  const uint32_t row = y->row[0];
  close_(y);
  hold(0);
  look1(0, o, o->shown, 64);                           // takes the change of y's rows along
  const int all = up && given(0, draws);
  held.signaledValue = first;                          // the uploads go on, queue 0 stands
  int early = 0;
  for (int i = 0; i < 100 && !(early = execRowFree(ex, row)); i++) { execPlacesLook(ex); usleep(1000); }
  execLevelsStats(ex, &b);
  const int changes = all && b.rows_released_changed != a.rows_released_changed;   // else the number may well be free: nothing in the ticket writes to it
  taken_reached += changes;
  if (early && changes) { fails++; fprintf(stderr, "FAIL row %u is free while a ticket that changes it has not run, try %d\n", row, again); }
  if (!early) { let_go(); for (int i = 0; i < 3000 && !execRowFree(ex, row); i++) { if (i % 100 == 99) settle(1); usleep(1000); } }
  const uint32_t own = z->row[0];
  if (!execRowFree(ex, row) || !execViewRow(ex, row, 1, z->h, 0, 0, 0)) stop("the released row did not become free");
  z->row[0] = row;
  let_go();
  drain();
  look1(again & 1, z, 0, 64);
  drain();
  execRowReleaseAfterQueued(ex, own);
  if (getenv("FRAMES_TELL")) printf("  try %d: uploads given %d, all given %d, changed %llu, free early %d\n", again, up, all, b.rows_released_changed - a.rows_released_changed, early);
}
// A texture in use gets finer levels, so it is made anew, and all its levels are written again; then it is read, and released before the
// executor has come to any of it. A row that is left out keeps the texture from before: coarser levels, with what was in them before.
// again: the look's queue, whether the uploads stand still for a while, the way of the conversions.
static uint32_t older_reached;
static void older_picture(int again) {
  T *y = &tex[1];
  if (y->h) close_(y);
  settle(3);
  open_(y, 2);
  drain();
  look1(0, y, 2, 64);                                  // its rows show it
  drain();
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  const uint32_t f = fails, before = looks_done;
  execGate(ex, 1);
  y->id ^= 64;                                         // what was in it before counts as wrong now
  for (uint32_t m = 0; m < y->s->levels; m++) paint(y, m);
  name(y, 0);
  y->shown = 0;
  convert(y, from(y, 0), again >> 2 & 1 ? REVIVE : UPLOAD, 0);
  look1(again & 1, y, 0, 64);
  close_(y);
  const int queued = looks_done == before;
  if (again >> 1 & 1) hold(2);
  execGate(ex, 0);
  if (again >> 1 & 1) { usleep(20000); let_go(); }
  drain();
  execLevelsStats(ex, &b);
  older_reached += queued && b.finer != a.finer;
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u: made anew %llu, %s\n", again, again & 1, b.finer - a.finer, fails != f ? "WRONG" : "right");
  settle(2);
  y->id ^= 64;
  for (uint32_t m = 0; m < y->s->levels; m++) paint(y, m);
}
enum { ORDERS = 46, EMPTY = 45, CHANGES = 44, ONCE_FENCE = 43, RELEASED = 37, TAKEN = 38, OLDER = 39, RUNNING = 40, SAME = 41, SAME_FENCE = 42, KNOWN = 21, SECOND = 26, TWICE = 29, EARLIER = 32 };          // KNOWN to second - 1: for FRAMES_OWN=1, run only when asked for by name; without it the older look is wrong
// Names stay when orders are added; the numbers may change.
// The slot shows `old`, which is made anew for finer levels. That ticket is with Metal and stands still, so the slot's row shows the texture that the
// change replaces; then the game writes x into the slot (STAGE_KEPT). Three looks are older than the write and have to find `old`: W1 before the
// change, W2 encoded behind it, W3 not encoded yet. In half the tries new textures take the places that become free while W2 runs.
// frames_mutant.py kept, coming.
static uint32_t changes_reached[2];
static void old_changes(T *x, int again) {
  const uint32_t q = again & 1, fill = again >> 1 & 1;
  T *old = &tex[1];
  if (!hw_queue[1]) stop("the engine's queues were not found; is XNATIVE_ASYNC_COMPUTE=0?");
  if (old->h) close_(old);
  fewer_fillers(10);
  settle(3);
  more_fillers(100);
  open_(old, 2);
  drain();
  fewer_fillers(7);                                    // the places that are free now have the bytes of others
  settle(2);
  look1(0, old, 2, 64); look1(0, x, x->shown, 64);     // takes the changes of rows that are due
  drain();
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  hold(0); hold(1);
  Flight *w[3];
  w[0] = look1(q, old, 2, 64);
  const uint64_t was = *hw_last[0];
  name(old, 0);
  convert(old, 3, again >> 2 & 1 ? QUEUE0 : UPLOAD, 0);
  int begun = given(0, was);
  for (int i = 0; i < 20000 && begun; i++) { execLevelsStats(ex, &b); if (b.finer != a.finer) break; usleep(50); }
  const uint64_t then = *hw_last[q];
  w[1] = look1(q, old, 2, use_long);
  begun = begun && given(q, then);
  execGate(ex, 1);
  convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);
  w[2] = look1(!q, old, 2, 64);
  const uint32_t to = x->row[x->shown];
  const int ok = execTexUploadNeedsWait(ex, x->h) && execStageViewRowForUpload(ex, x->h, to, 1, old->row[2], 1, 0);
  for (int i = 0; i < 3; i++) {
    w[i]->older = 2;
    if (!ok) continue;                                 // as after a wait: they have run before the slot is written
    ((Item *)guest(slot_va((uint32_t)(w[i] - flight)), sizeof(Item), MEM_W))->row = to;
    memHostEnd(mem, slot_va((uint32_t)(w[i] - flight)), sizeof(Item));
  }
  execLevelsStats(ex, &b);
  SAID(x, "into the slot of texture %u, whose levels change, %s", old->id, ok ? "row staged" : "not staged");
  const int counts = begun && ok && b.staged_kept_runs != a.staged_kept_runs;
  changes_reached[fill] += counts;
  if (getenv("FRAMES_TELL")) printf("  try %d: change with Metal %d, staged %d, reason %u, over the replaced view %llu\n", again, begun, ok, ok ? 0 : t_exec_stage.why, b.staged_kept - a.staged_kept);
  let_go();
  usleep(fill ? 3000 : 0);
  execGate(ex, 0);
  if (fill) for (int i = 0; i < 8; i++) { more_fillers(16); usleep(1000); }
  drain();
  old->shown = 0;
  look1(0, x, x->shown, 64); look1(1, old, 0, 64);
  drain();
}
// The game writes y into the slot of x before anything is queued for y, which has no storage (LATE_BLACK 2). Work handed over before has to find x; work
// behind it finds the empty view, not x's old texture, until y is converted, and y after that. again: the older look's queue; whether it is queued
// or runs; whether a look comes before y's conversion, so that the row is released while y has no storage. frames_mutant.py dropped, empty, releasing.
static uint32_t empty_reached[2], empty_released;      // tries in which the older work ran, was queued; in which the release was seen while it still had to run
static void empty_over_read(T *x, int again) {
  const uint32_t q = again & 1, queued = again >> 1 & 1, first = !(again >> 2 & 1);
  T *y = &tex[1];
  if (y->h) close_(y);
  settle(3);
  whole = again % 3 == 2;                              // all levels at once: its change is made with the storage, not found at encoding
  open_rows(y);
  whole = 0;
  y->shown = 0;
  const uint64_t committed = execCommitted(ex);
  if (queued) execGate(ex, 1);
  Flight *w = look1(q, x, x->shown, queued ? 64 : use_long);
  w->older = 1 + queued;
  for (int i = 0; i < 20000 && !queued && execCommitted(ex) == committed; i++) usleep(50);
  if (!queued) execGate(ex, 1);
  const uint32_t to = y->row[0], was = x->row[x->shown];
  const uint64_t mark = w->mark, at = slot_va((uint32_t)(w - flight));
  const int late = execRowLate(ex, to, 1) && execRowLateBlack(ex, to, 1, was, 1, 0);
  const int ok = late && execStageViewRowForUpload(ex, y->h, to, 1, was, 1, 0);
  if (late && ok) {                                    // a second slot, which shows nothing: it must not take over what the first one had
    T *z = &tex[2];
    if (z->h) close_(z);
    open_rows(z);
    const int none = execRowLateBlack(ex, to, 1, 0, 0, 0), empty = execRowLateBlack(ex, to, 1, z->row[0], 1, 0), shows = execRowLateBlack(ex, to, 1, was, 1, 0), alone = execRowLateBlack(ex, z->row[0], 1, 0, 0, 0);
    if (none != 2 || empty != 2 || shows != 1 || alone) { fails++; fprintf(stderr, "FAIL the row staged for one slot: %d for an empty slot, %d for one with an empty texture, %d for one that shows something; %d for a row that is not staged\n", none, empty, shows, alone); }
    close_(z);                                         // nothing was loaded into it: what comes next must not look at it
  }
  if (late && !ok) { fails++; fprintf(stderr, "FAIL the row of the empty texture was not staged, reason %u, try %d\n", t_exec_stage.why, again); }
  ((Item *)guest(at, sizeof(Item), MEM_W))->row = to;  // unstaged too: as the game's write has it
  memHostEnd(mem, at, sizeof(Item));
  empty_reached[queued] += !ended(at + 8192, mark);
  SAID(y, "into the slot of texture %u without storage, %s", x->id, ok ? "row staged" : "not staged");
  if (first) {
    look_nothing = 1;
    Flight *n = look1(!q, y, 0, 64);
    look_nothing = 0;
    Item *item = guest(slot_va((uint32_t)(n - flight)), sizeof(Item), MEM_W);
    item->row = to;
    memHostEnd(mem, slot_va((uint32_t)(n - flight)), sizeof(Item));
    const uint64_t c = execCommitted(ex);
    execGate(ex, 0);
    if (again < 8) drain();
    else {                                             // the storage comes right behind the release, which nobody has waited for
      uint64_t had = c;
      for (int i = 0, still = 0; i < 20000 && still < 40; i++) { usleep(50); const uint64_t n1 = execCommitted(ex); still = n1 != had ? 0 : still + (n1 != c); had = n1; }
      // The release waits for the older work, and until it has run the row shows x: neither a slot that shows nothing nor another may get it as it is.
      const int late2 = execRowLate(ex, to, 1), none = execRowLateBlack(ex, to, 1, 0, 0, 0), shows = execRowLateBlack(ex, to, 1, was, 1, 0);
      if (ok && execRowChanging(ex, to, 1)) {
        empty_released++;
        if (!late2 || none != 2 || shows != 1) { fails++; fprintf(stderr, "FAIL the release still has to run, try %d: late %d, for an empty slot %d, for one that shows something %d\n", again, late2, none, shows); }
      }
    }
    execGate(ex, 1);
  }
  name(y, 0);
  convert(y, from(y, 0), again >> 3 & 1 ? QUEUE0 : UPLOAD, 0);
  look1(q, y, 0, 64);
  execGate(ex, 0);
  drain();
  if (getenv("FRAMES_TELL")) printf("  try %d, queue %u, the older work %s: late %d, staged %d\n", again, q, queued ? "is queued" : "runs", late, ok);
}
static const char *const order_name[ORDERS] = {
  "older-draw", "older-draw-compute", "rewrite-long-draw", "rewrite-long-draw-early", "first-fill", "two-parts", "coarser-then-finer", "other-levels", "written-again",
  "moves", "moves-written", "smaller", "smaller-written", "new-slot", "new-slot-finer-due", "slot-taken-over", "own-slot-finer", "written-behind-look", "copied-while-read", "staged-twice", "slot-read-by-older",
  "slot-read-by-older-in-use", "empty-slot-in-use", "slot-read-by-older-draw", "written-by-us", "written-by-game",
  "own-row-early-upload", "own-row-pages-before", "own-row-pages-behind", "slot-written-twice", "slot-written-twice-empty", "slot-written-twice-work-between",
  "staged-one-upload", "staged-part-missing", "staged-storage-back", "staged-new-usage", "staged-revive",
  "released-behind-look", "released-row-taken", "released-old-picture", "early-upload-running",
  "slot-written-twice-same", "slot-written-twice-same-fence", "slot-written-once-fence", "old-levels-change", "empty-over-read"};
static uint32_t order_of(const char *what) {           // ORDERS: there is none
  char *end;
  const unsigned long n = strtoul(what, &end, 10);
  if (*what >= '0' && *what <= '9' && !*end) return n < ORDERS ? (uint32_t)n : ORDERS;
  uint32_t k = 0;
  while (k < ORDERS && strcmp(what, order_name[k])) k++;
  return k;
}
static void order(uint32_t k, int times) {
  static const char *const what[ORDERS] = {
    "finer: slot rewritten, an older draw encoded before the conversion", "finer: the same, the older draw on the compute queue", "finer: slot rewritten while a long draw reads", "finer: the same, by the early way, the draw on the compute queue",
    "first fill", "finer: a level filled in two parts", "coarser, then finer at once", "conversions of other levels while a long draw reads", "a level written again while a long draw reads",
    "moves, nothing named", "moves, written just before", "smaller, nothing named", "smaller, written just before",
    "made anew in a new slot and read at once", "the same, with finer levels of another texture due",
    "another texture in the slot, the one before made anew", "a finer level in the slot, its last conversion on queue 2", "a level written again behind the look",
    "copied into a second slot while older work reads it through the first",
    "staged for two slots, work handed over between the two",
    "older work reads the slot that is overwritten", "the same, the new texture in use through another slot",
    "a slot with the empty view gets a texture in use through another slot, older work reads the slot",
    "older indirect draws read the slot that is overwritten, the new texture in use through another slot",
    "older work reads the slot, the new texture can be written, but only our conversions do", "the same, the game can write it too",
    "a second slot with a row of its own, an early upload into a texture in use", "the same, its pages moved just before the upload", "the same, its pages moved just behind the upload",
    "a slot written twice with no work in between, older work reads it", "the same, the slot held the empty view", "the same with work in between: that has to be waited for",
    "older work reads the slot, the new texture gets its storage", "the same, a part of it is uploaded later", "the same, it had given its storage back",
    "older work reads the slot, the new texture is made anew so that we can write it", "older work reads the slot, the only upload goes ahead of queued draws",
    "converted, read, and released before any of it ran", "a released row changes in a later ticket, then another texture gets its number",
    "made anew with finer levels and written again, read, and released before any of it ran",
    "finer: an early upload is with Metal and has not ended, the slot goes to its level at once",
    "a slot written twice with work in between, both times the same texture", "the same, the older work waits for a fence that comes before the second write or when the work in between has ended",
    "a slot written once, the older work waits for a fence",
    "older work reads the slot, whose texture is made anew with finer levels in a ticket that has not run",
    "older work reads the slot, the new texture has no storage and nothing is queued for it yet"};
  order_now = what[k]; said_of_order = 0;
  const uint32_t v0 = twice_written[0], v1 = twice_written[1], f0 = fails, e0 = empties, u0 = under, o0 = over, w0 = own_reached, h0 = behind_reached, c0 = use_reached[0], q0 = use_reached[1], s0 = use_staged, t0 = twice_reached, r0 = slot_reached[0], r1 = slot_reached[1], l1 = wrong_looks[1], l2 = wrong_looks[2], l0 = wrong_looks[0], l3 = wrong_looks[3], n0 = plain_n[0], n1 = plain_n[1], n2 = plain_n[2], bad0 = plain_bad, m0 = second_reached[0], m1 = second_reached[1], y0 = early_reached[0], y1 = early_reached[1];
  const uint32_t ch0 = changes_reached[0], ch1 = changes_reached[1], em0 = empty_reached[0], em1 = empty_reached[1], er0 = empty_released;
  const uint32_t g0 = released_reached, g1 = taken_reached, g2 = older_reached, g3 = early_with_metal, g4 = early_overtaken;
  memset(either_saw, 0, sizeof either_saw); memset(once_reached, 0, sizeof once_reached);
  memset(same_skipped, 0, sizeof same_skipped); memset(same_waited, 0, sizeof same_waited); memset(same_tries, 0, sizeof same_tries); same_w2_stood = 0;
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  for (int again = 0; again < (times ? times : k == RELEASED ? 48 : k == TAKEN ? 6 : k == OLDER ? 16 : k == RUNNING ? 12 : k == SAME ? 8 * KINDS : k == SAME_FENCE ? 4 * KINDS : k >= 15 ? 18 : k < 9 ? 8 : 4); again++) @autoreleasepool {
    step++;
    T *x = fresh(2);
    if (k <= 1) {
      execGate(ex, 1);                                 // queued, not encoded yet, as while the executor is busy
      Flight *f = look1(k, x, 0, 64);                  // it was recorded before; when it runs, the slot has the new descriptor
      finer(x, 0, UPLOAD, 0, f, 0);
      execGate(ex, 0);
    } else if (k == 2 || k == 3) {
      look1(k == 3, x, 2, 200000);
      usleep((uint32_t)again * 300);
      finer(x, 0, k == 3 ? EARLY : UPLOAD, 0, NULL, 0);
      look1(0, x, 0, 64);
    } else if (k == 4) {
      close_(x); settle(2);
      open_(x, 3);
      look1(0, x, 3, 64);
    } else if (k == 5) {
      execGate(ex, 1);
      finer(x, 0, UPLOAD, 1, NULL, 0);
      execGate(ex, 0);
    } else if (k == 6) {
      give_back(x, 3);
      convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);
      execGate(ex, 1);
      Flight *f = look1(0, x, 0, 64);
      finer(x, 0, UPLOAD, 0, f, 0);
      execGate(ex, 0);
    } else if (k <= 8) {
      look1(0, x, 2, 200000);
      for (int i = 0; i < 6; i++) { usleep(200); if (k == 8) { x->version++; paint(x, 2); } convert(x, k == 8 ? 4 : 1u << (3 + i), UPLOAD, 0); }
    } else if (k == 15) {
      if (!tex[2].h) open_(&tex[2], 1);
      other_slot(x, again);
    } else if (k == EMPTY) {
      empty_over_read(x, again);
    } else if (k == CHANGES) {
      old_changes(x, again);
    } else if (k == ONCE_FENCE) {
      written_once(x, again);
    } else if (k >= SAME) {
      same_twice(x, again, k == SAME_FENCE);
    } else if (k == RELEASED) {
      released(x, again);
    } else if (k == TAKEN) {
      row_taken(again);
    } else if (k == RUNNING) {
      early_running(again);
    } else if (k == OLDER) {
      older_picture(again);
    } else if (k >= EARLIER) {
      staged_early(again, (int)k - EARLIER);
    } else if (k >= TWICE) {
      written_twice(x, again, (int)k - TWICE);
    } else if (k >= SECOND) {
      second_slot(x, again, (int)k - SECOND);
    } else if (k >= 24) {
      if (k == 24) plain_slot(again, 0); else { plain_slot(again, 1); plain_slot(again, 2); }
    } else if (k >= 20) {
      slot_read(x, again, (int)k - 20);
    } else if (k == 19) {
      staged_twice(x, again);
    } else if (k == 18) {
      if (!again) reasons(x);
      row_in_use(x, again);
    } else if (k == 17) {
      behind_look(x, again);
    } else if (k == 16) {
      own_slot(x, again);
    } else if (k >= 13) {
      // Nothing waits here: the slot is new, and work handed over after an upload comes after it (execTexUploadNeedsWait).
      T *o = &tex[1];
      if (o->h) close_(o);
      settle(2);
      open_(o, 2); drain();
      for (int i = 0; i < 12; i++) {
        room(4);
        T *y = &tex[2 + (uint32_t)(again * 12 + i) % (ntex - 2)];
        if (y->h) close_(y);
        look1(i & 1, x, 2, i % 3 ? 3000 : 60000);      // so that the queues have something to do
        if (i % 4 == 3) usleep(1500);
        if (k == 14) { if (o->shown) { name(o, o->shown - 1); convert(o, 1u << (o->shown - 1), UPLOAD, 0); o->shown--; } else { drain(); close_(o); open_(o, 2); } }
        open_(y, 0);
        look1(i >> 1 & 1, y, 0, 64);
        look1(~i >> 1 & 1, y, 0, 64);
      }
    } else others(k >= 11, k == 10 || k == 12);
    drain();
    look1(0, x, x->shown, 64);
    drain();
  }
  execLevelsStats(ex, &b);
  if (k >= 15) printf("staged rows met %llu, waiting changes of others dropped %llu\n", b.staged_met - a.staged_met, b.rows_of_others - a.rows_of_others);
  int same_all = 1;                                    // every kind that needs no wait went without, with W1 running and queued; the others waited
  for (uint32_t i = 0; i < KINDS; i++) if (!planted("late")) same_all &= i == COARSER || i == UNFILLED ? same_waited[i] != 0 : same_skipped[i][1] && (k == SAME_FENCE || same_skipped[i][0]);
  const int reached = k == EMPTY ? empty_reached[0] != em0 && empty_reached[1] != em1 && empty_released != er0 : k == CHANGES ? changes_reached[0] != ch0 && changes_reached[1] != ch1 : k == ONCE_FENCE ? once_reached[0] && once_reached[1] : k >= SAME ? same_all : k == RELEASED ? released_reached != g0 : k == TAKEN ? taken_reached != g1 : k == OLDER ? older_reached != g2 : k == RUNNING ? early_with_metal != g3 : k >= EARLIER ? early_reached[0] != y0 && early_reached[1] != y1 : k >= TWICE ? twice_written[0] != v0 && twice_written[1] != v1 : k >= SECOND ? second_reached[0] != m0 && second_reached[1] != m1 : k == 24 ? plain_n[0] != n0 : k == 25 ? plain_n[1] != n1 && plain_n[2] != n2 : k >= 20 ? slot_reached[0] != r0 && ((k >= 21 && !own_on) || slot_reached[1] != r1) : k == 19 ? twice_reached != t0 : k == 18 ? use_reached[0] != c0 && use_reached[1] != q0 : k == 17 ? behind_reached != h0 : k == 16 ? own_reached != w0 : k == 15 ? b.rows_of_others != a.rows_of_others || b.staged_met != a.staged_met :
                      k < 9 || k >= 13 || over != o0;
  printf("%s, %s: %s (%u looks failed, %u with empty levels; %u looks saw the change, %u were under way; finer %llu, coarser %llu, moved %llu)\n", order_name[k], what[k], fails != f0 ? "WRONG" : !reached ? (not_run++, "NOT RUN, its case was not reached") : "right", fails - f0, empties - e0, under - u0, over - o0, b.finer - a.finer, b.coarser - a.coarser, b.moved - a.moved);
  // slot-taken-over: rows_of_others: the change that would have shown the other texture came, and was not made. An engine that stores no
  // changes for staged rows cannot count that: there staged_met has to do. That says less: only that a staged row's texture was made anew.
  const char *const by = k != 15 || !reached ? "" : b.rows_of_others != a.rows_of_others ? ", reached by rows_of_others" : ", reached by staged_met alone";
  if (k == 15) printf("%s %s: rows_of_others %llu, staged_met %llu%s\n", fails != f0 ? "FAIL" : reached ? "PASS" : "NOT RUN", order_name[k], b.rows_of_others - a.rows_of_others, b.staged_met - a.staged_met, by);
  if (k == 18) printf("older work ran during the copy in %u tries, was queued in %u; the row was staged in %u\n", use_reached[0] - c0, use_reached[1] - q0, use_staged - s0);
  if (k >= TWICE && k < EARLIER) printf("tries that count: older work ran in %u, was queued in %u\n", twice_written[0] - v0, twice_written[1] - v1);
  else if (k >= SECOND && k < TWICE) printf("tries that count: older work ran in %u, was queued in %u\n", second_reached[0] - m0, second_reached[1] - m1);
  if (k >= EARLIER && k < RELEASED) printf("tries that count: older work ran in %u, was queued in %u; wrong looks: older that ran %u, older that was queued %u, all others %u\n", early_reached[0] - y0, early_reached[1] - y1, wrong_looks[1] - l1, wrong_looks[2] - l2, wrong_looks[0] - l0);
  if (k >= EARLIER && k < RELEASED) printf("with XNATIVE_MEMGATE=1: held back because an upload overtook older work %llu (%llu tickets, %llu waits), for new storage %llu, new usage %llu; with more uploads %llu, unfinished work beside %llu\n",
                           b.early[2] - a.early[2], b.early_tickets - a.early_tickets, b.early_waits - a.early_waits, b.early[0] - a.early[0], b.early[1] - a.early[1],
                           b.early_more - a.early_more, b.early_beside - a.early_beside);
  if (k == 24 || k == 25) printf("staged as it should be in %u, %u and %u tries, not in %u\n", plain_n[0] - n0, plain_n[1] - n1, plain_n[2] - n2, plain_bad - bad0);
  if (k >= 20 && k < SECOND) printf("tries that count: older work ran in %u, was queued in %u; wrong looks: older that ran %u, older that was queued %u, all others %u\n", slot_reached[0] - r0, slot_reached[1] - r1, wrong_looks[1] - l1, wrong_looks[2] - l2, wrong_looks[0] - l0);
  static const char *const kinds[KINDS] = {"finer", "finer, made anew", "the same view", "coarser", "not filled yet"};
  if (k == SAME || k == SAME_FENCE) for (uint32_t i = 0; i < KINDS; i++)
    printf("%s: %u tries; no wait and all still open: %u with older work that ran, %u with older work that was queued; waited %u\n", kinds[i], same_tries[i], same_skipped[i][0], same_skipped[i][1], same_waited[i]);
  if (k == ONCE_FENCE) printf("fence before the later work: %u tries, the older work found the old texture in %u, the whole new one in %u, neither in %u\nfence when the later work had ended: %u tries, the old texture in %u, the whole new one in %u, neither in %u; wrong looks of the later work %u, of others %u\n",
                              once_reached[0], either_saw[0][0], either_saw[0][1], either_saw[0][2], once_reached[1], either_saw[1][0], either_saw[1][1], either_saw[1][2], wrong_looks[3] - l3, wrong_looks[0] - l0);
  if (k == SAME_FENCE) printf("W1, fence before the second write: the old texture in %u tries, the whole new one in %u, neither in %u; fence when W2 had ended: %u, %u, %u\n",
                              either_saw[0][0], either_saw[0][1], either_saw[0][2], either_saw[1][0], either_saw[1][1], either_saw[1][2]);
  if (g_xn_levels_check && (k == SAME || k == SAME_FENCE) && !planted("late")) {   // one question a try
    uint64_t went = 0, no = 0, kept = 0;
    for (uint32_t i = 0; i < KINDS; i++) { kept += same_waited[i]; went += same_tries[i] - same_waited[i]; }
    for (uint32_t i = 1; i < 8; i++) no += b.same_no[i] - a.same_no[i];
    if (planted("before")) kept = 0;                   // not asked at all
    if (b.same_staged - a.same_staged != went || no != kept) { fails++; fprintf(stderr, "FAIL the counts: no wait %llu, and there were %llu; refused %llu, and there were %llu\n", b.same_staged - a.same_staged, went, no, kept); }
  }
  if (k == SAME || k == SAME_FENCE) printf("wrong looks: older that ran (W1) %u, that was queued (W1) %u, in between (W2) %u, all others %u; W2 ended first in %u; with XNATIVE_MEMGATE=1: no wait %llu, refused: texture %llu, made anew %llu, view %llu, levels %llu, whole %llu, time %llu\n",
                        wrong_looks[1] - l1, wrong_looks[2] - l2, wrong_looks[3] - l3, wrong_looks[0] - l0, same_w2_stood, b.same_staged - a.same_staged, b.same_no[1] - a.same_no[1], b.same_no[2] - a.same_no[2], b.same_no[3] - a.same_no[3], b.same_no[4] - a.same_no[4], b.same_no[5] - a.same_no[5], b.same_no[6] - a.same_no[6]);
  if (k == CHANGES) printf("tries that count: %u, and %u with new textures while the older work ran; staged over a change that ran %llu, that waited %llu\n", changes_reached[0] - ch0, changes_reached[1] - ch1,
                           b.staged_kept_runs - a.staged_kept_runs, (b.staged_kept - a.staged_kept) - (b.staged_kept_runs - a.staged_kept_runs));
  if (k == RUNNING) printf("tries that count: %u; the look overtook the upload in %u\n", early_with_metal - g3, early_overtaken - g4);
  mem_line("after");
  if (k >= 16) printf("%s %s\n", fails != f0 ? "FAIL" : reached ? "PASS" : "NOT RUN", order_name[k]);
}

// by chance
static void random_run(uint32_t seed, uint32_t steps) { @autoreleasepool {
  static const char *const kind[] = {"everything", "only finer", "only moves", "only smaller"};
  const uint32_t f0 = fails, e0 = empties, u0 = under, o0 = over, only = seed % 4;
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  order_now = kind[only]; seed_now = seed; said_of_order = 0;
  rng = 0x9E3779B97F4A7C15ull * (seed + 1);
  for (uint32_t i = 0; i < ntex; i++) if (!tex[i].h) open_(&tex[i], rnd() % ROWS);
  drain();
  execPlacesMoveEvery(ex, only == 0 || only == 2);
  for (uint32_t n = 0; n < steps; n++) @autoreleasepool {
    step++;
    T *x = &tex[rnd() % ntex];
    uint32_t what = rnd() % 16;
    // Moves and shrinks alone: long work that reads everything has to be under way, so it is seldom waited for.
    if (only > 1) {
      if (n % 50 == 0) {
        drain();
        if (only == 2) { more_fillers(100); drain(); fewer_fillers(9); settle(3); }
        else { for (uint32_t i = 0; i < ntex; i++) if (tex[i].shown) finer(&tex[i], 0, UPLOAD, 0, NULL, 0); drain(); }
      }
      if (n % 6 == 0) { room(FLIGHTS - 3); if (only == 3) for (int i = 0; i < 4; i++) { T *y = &tex[rnd() % ntex]; uint32_t used = 0;
          for (uint32_t f = 0; f < FLIGHTS; f++) for (uint32_t k = 0; flight[f].mark && k < flight[f].n; k++) used |= flight[f].of[k] == y && flight[f].base[k] < 3;
          if (!used && y->shown < 3) give_back(y, y->shown + 1 + rnd() % (3 - y->shown)); }
        look_all(rnd() & 1, 60000); }
      if (what >= 5 && what < 12) what = 12;           // conversions of what is named: with each the engine moves or shrinks some
    }
    if (what < 5) {                                    // a frame: many textures at once
      T *of[MOST]; uint32_t base[MOST], k = 0;
      for (uint32_t i = 0; i < ntex; i++) if (rnd() % 3) { of[k] = &tex[i]; base[k++] = MAX(tex[i].shown, rnd() % 4 ? 0 : rnd() % ROWS); }
      if (k) look(rnd() & 1, k, of, base, rnd() % 4 ? 64 : 4096 + rnd() % 30000);
    } else if (what < 9 && x->shown) {
      const uint32_t to = rnd() % x->shown;
      const int part = rnd() % 3 == 0;
      room(4);
      Flight *f = NULL;
      if (part || rnd() & 1) execGate(ex, 1), f = look1(rnd() & 1, x, to, 64 + rnd() % 4096);   // recorded before
      finer(x, to, (int)(rnd() % 3), part, f, 0);
      execGate(ex, 0);
      if (rnd() & 1) look1(rnd() & 1, x, to, 256);
    } else if (what < 12) {                            // the scan worker: only when all work that used the levels has ended
      const uint32_t to = 1 + rnd() % (ROWS - 1);
      int used = 0;
      if (only == 1) drain();
      for (uint32_t i = 0; i < FLIGHTS; i++) if (!look_ended(i)) for (uint32_t k = 0; k < flight[i].n; k++) used |= flight[i].of[k] == x && flight[i].base[k] < to;
      if (!used && to > x->shown) { give_back(x, to); if (only == 1) { convert(x, 1u << (x->s->levels - 1), UPLOAD, 0); drain(); } }
    } else if (what < 14) {
      const uint32_t m = x->shown + rnd() % (x->s->levels - x->shown);
      if (only > 1 && rnd() & 1) { convert(x, 1u << (x->s->levels - 1), QUEUE0, 0); usleep(300); }
      x->version++;
      SAID(x, "the CPU writes level %u", m);
      paint(x, m);
      convert(x, 1u << m, (int)(rnd() % 3), 0);
    } else if (what == 14) {
      close_(x);
      open_(x, rnd() % ROWS);
    } else if (rnd() & 1 && (only == 0 || only == 2)) { if (rnd() & 1) more_fillers(rnd() % 60); else fewer_fillers(9);
    } else { tick(); execPlacesLook(ex); (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); if (rnd() % 8 == 0) usleep(2000); }
    if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  }
  drain();
  execPlacesMoveEvery(ex, 0);
  fewer_fillers(10);
  execLevelsStats(ex, &b);
  printf("seed %u, %s: %s (%u looks failed, %u with empty levels; %u looks saw a change, %u were under way; finer %llu, coarser %llu, moved %llu)\n", seed, kind[only], fails != f0 ? "WRONG" : only > 1 && over == o0 ? (not_run++, "NOT RUN, its case was not reached") : "right", fails - f0, empties - e0, under - u0, over - o0, b.finer - a.finer, b.coarser - a.coarser, b.moved - a.moved);
  mem_line("after");
} }

// What a row's change on the GPU costs: it comes behind all earlier work of all queues. Two queues are kept busy with looks; per round nothing,
// n small uploads, or the same uploads with n rows staged, all of whose changes fall into one ticket. Time per round, the median of 7 runs.
static int by_size(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void cost(void) {
  static const struct { uint32_t n, stage; const char *what; } v[] = {{0, 0, "nothing"}, {1, 0, "1 upload"}, {1, 1, "1 upload, 1 row changed"}, {8, 0, "8 uploads"}, {8, 1, "8 uploads, 8 rows changed"}};
  enum { VS = sizeof v / sizeof *v, RUNS = 7, ROUNDS = 120 };
  static double ms[VS][RUNS];
  uint32_t done[VS] = {0}, asked[VS] = {0};
  for (uint32_t i = 0; i < ntex; i++) if (!tex[i].h) open_(&tex[i], 1);
  drain();
  for (uint32_t i = 0; i < ntex; i++) look1(0, &tex[i], 1, 64);
  drain();
  uint32_t reps = 1u << 14;                            // a look of about 1 ms
  for (int i = 0; i < 12; i++) {
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int k = 0; k < 8; k++) look1(0, &tex[0], 1, reps);
    drain();
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t > 8000000ull) break;
    reps *= 2;
  }
  uint32_t next = 2;
  for (int run = 0; run < RUNS; run++) for (uint32_t i = 0; i < VS; i++) @autoreleasepool {
    drain();
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int k = 0; k < ROUNDS; k++) {
      room(FLIGHTS - 6);
      look1(1, &tex[1], 1, reps);
      for (uint32_t n = 0; n < v[i].n; n++) {
        T *x = &tex[next]; next = next + 1 < ntex ? next + 1 : 2;
        convert(x, 1u << (x->s->levels - 1), UPLOAD, 0);
        if (!v[i].stage) continue;
        asked[i]++;
        done[i] += execStageViewRowForUpload(ex, x->h, x->row[1], 1, tex[0].row[1], 1, 0) != 0;
      }
      look1(0, &tex[0], 1, reps);
    }
    drain();
    ms[i][run] = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t) / 1e6 / ROUNDS;
  }
  printf("cost: looks of %u reads on two queues, %d rounds a run\n", reps, ROUNDS);
  for (uint32_t i = 0; i < VS; i++) {
    qsort(ms[i], RUNS, sizeof **ms, by_size);
    printf("cost: %-26s %.3f ms a round (%.3f to %.3f), rows changed %u of %u\n", v[i].what, ms[i][RUNS / 2], ms[i][0], ms[i][RUNS - 1], done[i], asked[i]);
  }
}

static int test_main(int argc, char **argv) { @autoreleasepool {
  if (getenv("XNATIVE_STAGED_WHOLE")) g_xn_staged_whole = atoi(getenv("XNATIVE_STAGED_WHOLE")) != 0;
  if (getenv("XNATIVE_STAGE_BUSY_ROW")) g_xn_stage_busy_row = atoi(getenv("XNATIVE_STAGE_BUSY_ROW")) != 0;
  const char *lease = getenv("XN_GPU_LEASE_HELD"), *direct = getenv("XNATIVE_TM_DIRECT");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 test_tm_frames [orders [N] | order NAME|NUMBER TIMES | seed [end]], through xn_lock.py gpu\n"); return 2; }
  const uint32_t one = argc > 1 && !strcmp(argv[1], "order") ? argc == 4 && atoi(argv[3]) > 0 ? order_of(argv[2]) : ORDERS : 0;
  if (one == ORDERS) {
    fprintf(stderr, "usage: test_tm_frames order NAME|NUMBER TIMES; there are\n");
    for (uint32_t k = 0; k < ORDERS; k++) fprintf(stderr, "  %2u %s\n", k, order_name[k]);
    return 2;
  }
  if (getenv("XNATIVE_STAGE_KEPT")) g_xn_stage_kept = atoi(getenv("XNATIVE_STAGE_KEPT")) != 0;
  own_on = getenv("FRAMES_OWN") && atoi(getenv("FRAMES_OWN")) == 1;
  g_xn_levels_check = getenv("XNATIVE_MEMGATE") && atoi(getenv("XNATIVE_MEMGATE"));   // as xnative_run
  beside = [@(argv[0]) stringByDeletingLastPathComponent];
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 3072);
  NSData *lib = [NSData dataWithContentsOfFile:[beside stringByAppendingPathComponent:@"tm_frames.metallib"]];
  if (!lib) { fprintf(stderr, "no tm_frames.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 1; i < PAGES; i++) pages[i] = pages[0] + i;
  first_page = pages[0];
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = VIEW_ROWS, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};   // queues: as xnative_run
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  execSetQueueType(ex, 1, EXEC_QUEUE_COMPUTE);
  execKernels(ex, texKernelSource());
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(0, &(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});
  execDrain(ex);
  char why[160] = "";
  looker = execPipeline(ex, &(ExecPipelineDesc){.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {8, 8, 1}}, why);
  if (!looker) stop(why);
  id engine = (__bridge id)execDevOf(ex);
  Ivar iv = class_getInstanceVariable(object_getClass(engine), "mscViews");
  id<MTLBuffer> table = iv ? object_getIvar(engine, iv) : nil;
  if (!table) stop("the table of converted shaders was not found");
  msc_table = table.gpuAddress;
  Ivar hw = class_getInstanceVariable(object_getClass(engine), "hw");
  held = [dev newSharedEvent]; passed = [dev newSharedEvent];
  for (uint32_t k = 0; hw && k < 3; k++) {
    id one = ((__unsafe_unretained id *)(void *)((char *)(__bridge void *)engine + ivar_getOffset(hw)))[k];
    Ivar q = one ? class_getInstanceVariable(object_getClass(one), "queue") : NULL;
    Ivar last = one ? class_getInstanceVariable(object_getClass(one), "signaled_ev") : NULL;
    if (!q || !last) break;
    hw_queue[k] = object_getIvar(one, q);
    hw_last[k] = (const volatile uint64_t *)(const void *)((char *)(__bridge void *)one + ivar_getOffset(last));
  }
  if (!execPlacesStart(ex)) stop("no places");
  const int on = direct && atoi(direct) == 1;
  for (int i = 0; on && i < 5000 && xnTmDirectState() == XN_TMD_STATE_CHECKING; i++) usleep(1000);
  if (on && xnTmDirectState() != XN_TMD_STATE_ON) stop("direct writing did not start");

  static const struct { uint32_t n, w, h, bc1; } kinds[] = {{10, 1024, 1024, 0}, {6, 2048, 1024, 1}, {2, 2048, 2048, 0}, {1, 4096, 2048, 0}, {5, 512, 512, 0}, {4, 512, 1024, 1}, {4, 256, 256, 0}, {4, 128, 128, 1}};
  uint64_t at = io;
  for (uint32_t k = 0; k < sizeof kinds / sizeof *kinds; k++) for (uint32_t i = 0; i < kinds[k].n; i++) {
    Shape *s = shape(kinds[k].w, kinds[k].h, kinds[k].bc1);
    if (at + s->l.bytes > io + LOOKS_AT) stop("too many textures");
    make(&tex[ntex], s, ntex + 1, at);
    ntex++;
    at += (s->l.bytes + 65535) & ~65535ull;
  }
  for (uint32_t i = 0; i < 4; i++) {
    Shape *s = shape(256, 256, PLAIN);
    if (at + s->l.bytes > io + LOOKS_AT) stop("too many textures");
    make(&plain[i], s, 60 + i, at);
    at += (s->l.bytes + 65535) & ~65535ull;
  }
  execStageOwnWrites(ex, own_on);
  rng = 1;
  mem_line("before");                                  // the time counts from here
  if (argc == 4 && !strcmp(argv[1], "order")) { order(one, atoi(argv[3])); argc = 2; argv[1] = "none"; }
  if (argc == 2 && !strcmp(argv[1], "cost")) { cost(); argv[1] = "none"; }
  const int none_more = argc > 1 && !strcmp(argv[1], "none"), only = argc > 1 && strcmp(argv[1], "orders");
  const uint32_t most = !only && argc > 2 ? (uint32_t)atoi(argv[2]) : ORDERS;   // orders N: the first N alone
  if (!only) for (uint32_t k = 0; k < ORDERS && k < most; k++) if (k < KNOWN || k >= SECOND) order(k, 0);
  const uint32_t lo = only ? (uint32_t)atoi(argv[1]) : 0, hi = none_more ? 0 : only ? argc > 2 ? (uint32_t)atoi(argv[2]) : lo + 1 : argc > 1 ? 0 : 40;
  for (uint32_t s = lo; s < hi; s++) random_run(s, 400);
  drain();
  ExecLevelsStats all;
  execLevelsStats(ex, &all);
  printf("STAGED_WHOLE %u: staged rows that changed to a complete texture whose rows showed nothing %llu, %llu of them beside queue 0; kept the old texture %llu times\n", g_xn_staged_whole, all.row_gaps, all.row_gaps_beside, all.staged_kept_old);
  printf("released rows that waited: at most %llu at once; changed while they waited %llu\n", all.rows_released_most, all.rows_released_changed);
  printf("rows of slots' own: %s, %u made\n", own_on ? "on" : "off", own_made);
  printf("%u looks at rows, %.1f million texels, %u saw a softer level; %u rows staged\n", looks_done, (double)reads / 1e6, softer, staged);
  char line[1536];
  xnTmDirectLine(line, sizeof line);
  if (on) printf("%s\n", line);
  for (uint32_t i = 0; i < ntex; i++) { if (tex[i].h) close_(&tex[i]); xnTmTexFree(tex[i].t); }
  settle(3);
  if (atomic_load(&engine_faults)) { fprintf(stderr, "FAIL the engine reports %s\n", engine_said); fails++; }
  static uint32_t none[PAGES];
  for (uint32_t i = 0; i < PAGES; i++) none[i] = MEM_NONE;
  submit(0, &(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  memLimitReport();
  printf("%s: %u looks failed, %u of them with empty levels; %u not run, their case was not reached\n", fails ? "FAILED" : not_run ? "NOT ALL RUN" : "ALL RIGHT", fails, empties, not_run);
  return fails ? 1 : not_run ? 3 : 0;
} }
// A crash says where, without a debugger: names and offsets of the program itself.
static void crashed(int sig, siginfo_t *si, void *ctx) {
  (void)ctx;
  void *at[48];
  char say[160];
  const int n = backtrace(at, 48), k = snprintf(say, sizeof say, "CRASH: signal %d at address %p, %s, seed %u, step %llu\n", sig, si->si_addr, order_now, seed_now, step);
  (void)!write(2, say, (size_t)k);
  backtrace_symbols_fd(at, n, 2);
  _exit(MEM_LIMIT_BROKEN);
}
int main(int argc, char **argv) {
  struct sigaction sa = {.sa_sigaction = crashed, .sa_flags = SA_SIGINFO | SA_RESETHAND};
  sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL); sigaction(SIGABRT, &sa, NULL); sigaction(SIGTRAP, &sa, NULL);
  setvbuf(stdout, NULL, _IOLBF, 0);
  return memLimitRc(test_main(argc, argv));
}
