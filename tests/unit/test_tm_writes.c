// CPU test, on the real executor, the real old engine (tex_store.c, coherence.rs), the real owner and the real src/gfx/xn_tm_game.c: no write-back
// may put older bytes over newer ones in game memory, and no write may get lost. Guest memory and the device are the stand-ins of
// test_map_busy_deadlock.c; nothing here touches the GPU. Every four bytes, in game memory and in textures alike, hold the version of the write they
// come from: the device draws a new number when it runs a command, the CPU when it stores. `truth` keeps the newest version for every four bytes of
// every physical page. OLDER a conversion texture -> memory puts a lower version over a higher one, and it is still there when all that can run has
// run LOST everything that can run has run, no surface has the bytes newer, and game memory is still behind the newest write The orders are random
// but legal: two accesses to the same 4 KiB of which one writes are either on one queue, or a fence is between them. test_tm_writes [first [seeds]]
// random orders without the open faults below, then the fixed cases; exit 1 = a fault that is not known test_tm_writes --open NAME first n random
// orders that may run into the open fault NAME: exit 1 with the first failing seed test_tm_writes --shrink SEED the shortest order that still fails; test_tm_writes --case NAME one fixed case: exit 1 = it shows its
// fault execute (gfx_queue.c) needs the whole gfx device, so its calls are repeated here in its order (run_lists). A rule that is taken out of
// gfx_queue.c itself is for tm_cut_mutants.py to find.
#define main map_busy_main
#include "test_map_busy_deadlock.c"
#undef main
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include "exec_upload.h"
#include "gfx_internal.h"
#include "tex_internal.h"
#include "xn_tm_again.h"
#include "xn_tm_free.h"
#include "xn_tm_game.h"
#include "xn_tm_guard.h"
#include "xn_tm_tex.h"

enum { SLOTS = 8, PAGES = 20, SCRATCH = 40, CELL = 4096, CELLS = SLOTS * 16, WORDS = MEM_PAGE / 4, PART = 16384, QUEUES = 3, MARKER = 3, SURFS = 2, NTM = 2, SROWS = 48, CPU = QUEUES };
static const uint64_t VA = MOCK_VA_BASE;
typedef unsigned __int128 Mask;   // one bit for each 4 KiB of the eight pages of addresses
#define BIT(c) ((Mask)1 << (c))
static Mask cells(uint32_t from, uint32_t n) { Mask m = 0; for (uint32_t i = 0; i < n; i++) m |= BIT(from + i); return m; }
static Mask parts_of(Mask m) { Mask r = 0; for (uint32_t p = 0; p < CELLS; p += 4) if (m >> p & 15) r |= (Mask)15 << p; return r; }

// The open faults. The random orders keep away from each unless its bit is set.
enum { HELD_EXPORT = 2, HELD_DRAW = 4, STORE_IN_GAP = 8, STALE_DRAW = 32, REMOVED_THEN_EDIT = 64, WRITE_BEHIND_EDIT = 128 };
static uint32_t allow;
enum { NO_FAULT, NO_COPY_LOCK, IGNORE_EDITS };
static int planted;

// the versions
typedef struct { uint32_t handle, w, h; uint64_t va; uint32_t *v; } DevTex;
static struct {
  pthread_mutex_t mu;
  Mem *mem;
  uint32_t last, truth[PAGES][WORDS], over[PAGES][WORDS];   // over: the version that a write-back put an older one over
  uint32_t suspects;
  DevTex tex[256]; uint32_t ntex;
  uint32_t older, lost, home_jobs, up_jobs;
  uint32_t watch_page, wrong_export;   // a raw export reached the replacement page
  uint32_t check_reads, reads, stale_reads;
  char what[400];
} V = {.mu = PTHREAD_MUTEX_INITIALIZER};
enum { ROW_COPIED, ROW_WAITED, ROW_RAW_EXPORT, ROW_PREMAP, ROW_CPU, ROW_HOME, ROW_REMOVED, ROW_BETWEEN, ROW_RAW_UP, ROWS_N };
static _Atomic uint32_t rows[ROWS_N];   // how often each row of the table was reached
static const char *const row_name[ROWS_N] = {"write-back behind a copy", "waited for", "export before a raw read", "export before a page edit", "CPU access", "home", "removed surface", "between copy and write-back", "taken behind a write by address"};
static int verbose;
static uint32_t step_no;

static uint32_t *word(uint64_t va, uint32_t **truth) {   // where the address leads now; exec's thread or a settled executor
  *truth = NULL;
  if (va < VA || va >= VA + SLOTS * MEM_PAGE) return NULL;
  const uint32_t p = V.mem->gpu_pages[(va - VA) / MEM_PAGE];
  if (p >= PAGES) return NULL;
  *truth = &V.truth[p][va % MEM_PAGE / 4];
  return (uint32_t *)(void *)&V.mem->page_data[p][va % MEM_PAGE];
}
static DevTex *dev_tex(uint32_t h) { for (uint32_t i = 0; i < V.ntex; i++) if (V.tex[i].handle == h) return &V.tex[i]; return NULL; }
static void add_tex(uint32_t h, uint32_t w, uint32_t rows_, uint64_t va) {
  pthread_mutex_lock(&V.mu);
  CHECK(V.ntex < 256, "textures");
  V.tex[V.ntex] = (DevTex){h, w, rows_, va, calloc((size_t)w * rows_, 4)};
  V.ntex++;
  pthread_mutex_unlock(&V.mu);
}
typedef struct { uint32_t ax[12], ay[12], az[8]; } Eq;
static const Eq eqs[] = {
#define EQ(mode, d3, samples, e, ...) {__VA_ARGS__},
#include "tex_equations.inc"
#undef EQ
};
static uint32_t bits(const uint32_t *axis, uint32_t v, uint32_t n) { uint32_t x = 0; for (uint32_t i = 0; i < n; i++) if (v >> i & 1) x ^= axis[i]; return x; }
// The elements of one conversion, as the kernel finds them (test_tm_tex.c, run): x, y and the place from the job's first byte.
typedef void (*Each)(void *ctx, uint32_t x, uint32_t y, uint64_t at);
static void elements(const GpuConvertJob *j, Each f, void *ctx) {
  const uint32_t *q = j->param, x0 = q[6] & 65535, y0 = q[6] >> 16, w = q[7] & 65535, h = q[7] >> 16, tx = q[2] & 65535, ty = q[2] >> 16;
  const uint32_t eq = q[0] & 255, log2 = q[0] >> 8 & 31, bw = q[0] >> 13 & 31, bh = q[0] >> 18 & 15, nb = log2 <= 8 ? 4 : log2 <= 12 ? 8 : log2 <= 16 ? 9 : 12;
  const uint64_t base = (uint64_t)q[4] << 32 | q[3];
  for (uint32_t y = 0; y < h; y++) {
    const uint32_t Y = y + y0 + ty, yz = eq == 255 ? 0 : bits(eqs[eq].ay, Y, nb < 11 ? nb : 11) ^ bits(eqs[eq].az, j->slice, 8);
    for (uint32_t x = 0; x < w; x++) {
      const uint32_t X = x + x0 + tx, ix = eq == 255 ? (X & ((1u << bw) - 1)) << j->kernel : bits(eqs[eq].ax, X, nb);
      const uint64_t at = base + ((uint64_t)(Y >> bh) * q[1] << log2) + ((uint64_t)(X >> bw) << log2) + (ix ^ yz);
      if (at < j->bytes) f(ctx, x + x0, y + y0, at);
    }
  }
}
typedef struct { const GpuConvertJob *j; DevTex *t; } Move;
static void move(void *ctx, uint32_t x, uint32_t y, uint64_t at) {
  const Move *m = ctx;
  uint32_t *truth, *g = word(m->j->va + at, &truth);
  if (!g || x >= m->t->w || y >= m->t->h) return;
  uint32_t *t = &m->t->v[y * m->t->w + x];
  if (!m->j->to_title) { *t = *g; return; }
  if (*t < *g) {   // write-backs of one list, of textures that lie over each other: the last of them has the newest. So judged when all have run
    uint32_t *o = &V.over[0][0] + (truth - &V.truth[0][0]);
    if (*o < *g) *o = *g;
    V.suspects++;
    if (verbose) printf("      texture %u: version %u over %u\n", m->t->handle, *t, *g);
  }
  *g = *t;
}
static void w_jobs(Mem *mem, const ExecConvert *j, uint32_t n) {
  pthread_mutex_lock(&V.mu);
  for (uint32_t i = 0; i < n; i++) {
    DevTex *t = dev_tex(j[i].texture);
    if (j[i].to_title) V.home_jobs++; else V.up_jobs++;
    const uint64_t watch = VA + 3 * MEM_PAGE;
    if (V.watch_page && j[i].to_title && j[i].va <= watch && watch < j[i].va + j[i].bytes &&
        mem->gpu_pages[3] == V.watch_page) V.wrong_export++;
    if (verbose) printf("      run %s %u %llx+%x\n", j[i].to_title ? "texture -> memory" : "memory -> texture", j[i].texture, (unsigned long long)(j[i].va - VA), (uint32_t)j[i].bytes);
    CHECK(t || !j[i].to_title, "a write-back of an unknown texture");
    if (t) { Move m = {&j[i], t}; elements(&j[i], move, &m); }   // unknown: the visitor of op_home, which nobody reads
  }
  pthread_mutex_unlock(&V.mu);
}
static uint32_t tm_at[256 * 256];   // texel -> four bytes, from the texture's start
static uint64_t place(const DevTex *t, uint32_t x, uint32_t y) { return t->va + 4ull * (t->w == 256 ? tm_at[y * 256 + x] : y * t->w + x); }
static void store(uint64_t va, uint64_t bytes, uint32_t v) {
  for (uint64_t a = va; a < va + bytes; a += 4) { uint32_t *truth, *g = word(a, &truth); if (g) *g = *truth = v; }
}
static void w_ops(Mem *mem, const ExecStream *s, uint32_t from, uint32_t to) {
  (void)mem;
  pthread_mutex_lock(&V.mu);
  for (uint32_t i = from; i < to; i++) {
    if (s->ops[i].op == EXEC_OP_COPY && s->copies[s->ops[i].at].to_va >= VA + SCRATCH * MEM_PAGE) {
      const ExecCopy *c = &s->copies[s->ops[i].at];
      if (V.check_reads && c->to_va == VA + (SCRATCH + 2) * MEM_PAGE) {
        V.reads++;
        for (uint64_t a = c->from_va; a < c->from_va + c->bytes; a += 4) {
          uint32_t *truth, *g = word(a, &truth);
          if (g && *g != *truth) { V.stale_reads++; break; }
        }
      }
      continue;
    }
    const uint32_t v = V.last + 1;
    if (s->ops[i].op == EXEC_OP_LABEL) { const ExecLabel *l = &s->labels[s->ops[i].at]; V.last = v; store(l->va, l->bytes, v); }
    if (s->ops[i].op != EXEC_OP_COPY) continue;
    const ExecCopy *c = &s->copies[s->ops[i].at];
    V.last = v;
    if (verbose) printf("      run command %u (version %u)\n", c->kind, v);
    if (c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL || c->kind == EXEC_COPY_FROM_TEXTURE) { store(c->to_va, c->bytes, v); continue; }
    DevTex *t = dev_tex(c->to_texture);
    CHECK(t && c->kind == EXEC_COPY_TO_TEXTURE, "an unknown command");
    for (uint32_t y = c->to_origin[1]; y < c->to_origin[1] + c->size[1]; y++)
      for (uint32_t x = c->to_origin[0]; x < c->to_origin[0] + c->size[0]; x++) {
        uint32_t *truth; (void)word(place(t, x, y), &truth);
        t->v[y * t->w + x] = v;
        if (truth) *truth = v;
      }
  }
  pthread_mutex_unlock(&V.mu);
}

// stand-ins that neither the harness nor the linked sources have
static _Atomic uint32_t armed[MOCK_NPAGES];
uint32_t xnTmGuardPageAt(Mem *m, uint64_t va) { return memGpuPageAt(m, va); }
void xnTmGuardProtect(Mem *m, const XnTmArm *a, uint32_t n) { (void)m; for (uint32_t i = 0; i < n; i++) if (a[i].page < MOCK_NPAGES) atomic_fetch_or(&armed[a[i].page], a[i].parts); }
void xnTmGuardOn(Mem *m, XnTm *t) { (void)m; (void)t; }
void xnTmGuardOff(Mem *m) { (void)m; }
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) {
  const ExecObject o = {.kind = EXEC_TEXTURE, .format = d->format, .type = d->type, .width = d->width, .height = d->height, .depth = 1, .levels = d->levels, .slices = 1, .samples = 1, .usage = 7};
  const ExecHandle h = execAdd(e, &o);
  if (h) execObject(h)->self_handle = h;
  return h;
}
static _Atomic int no_visitor;   // op_home gets no texture for its visitor, so it has to take the claim away
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return no_visitor ? 0 : execTexture(e, d); }
void *memHostBegin(Mem *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) {
  (void)bad;
  for (uint64_t p = va & ~0x3fffull; p < va + n; p += 0x4000)
    if (!mock_mem_fault(m, memGpuPageAt(m, p), p >> 14 & 3, access, p > va ? p : va, 1, 0)) return NULL;
  return m->page_data;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t n) { (void)m; (void)va; (void)n; }
// Shared heaps: this device has none.
int execPlacesStart(Exec *e) { (void)e; return 0; }
void execTexturePlace(ExecHandle h) { (void)h; }
void execPlacesLook(Exec *e) { (void)e; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }
void execLeftBoundAdd(Exec *e, const ExecConvert *j, uint64_t va, uint64_t bytes) { (void)e; (void)j; (void)va; (void)bytes; }
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx) { (void)e; (void)fn; (void)ctx; }
void execTextureId(ExecHandle h, uint32_t id) { (void)h; (void)id; }
void execTextureTellPlace(Exec *e, ExecHandle h) { (void)e; (void)h; }
uint32_t g_xn_levels_check;
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { (void)e; (void)d; return 0; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; (void)first; (void)raise; }
const XnTmOps *g_xn_tm_ops;
void gfxLock(GfxDevice *d) { (void)d; }
void gfxUnlock(GfxDevice *d) { (void)d; }
XnTmFree *xnTmFreeStartGame(struct GfxDevice *d, XnTm *t, void (*r)(void *, const XnTmFreeDesc *, uint32_t, uint32_t *, uint32_t *), void (*a)(void *), void (*w)(void *, uint64_t, const uint32_t *), void *c) { (void)d; (void)t; (void)r; (void)a; (void)w; (void)c; return NULL; }
void xnTmFreePresent(XnTmFree *f) { (void)f; }
void xnTmFreeQuit(XnTmFree *f) { (void)f; }
void xnTmFreeStop(XnTmFree *f) { (void)f; }
void xnTmFreeStatsGet(XnTmFree *f, XnTmFreeStats *s) { (void)f; (void)s; }
void xnTmFreeReport(XnTmFree *f, const char *w) { (void)f; (void)w; }

// the world
typedef struct { uint32_t id, tex; uint64_t va; Mask m; } Tm;
typedef struct { TexId id; uint32_t tex; uint64_t va; Mask m; int on, full_next; uint32_t drawn_on; } Surf;   // drawn_on: held queues with a draw of it
typedef struct Kept { struct Kept *next; } Kept;
typedef struct Commit { struct Commit *next; uint64_t ticket; XnCohRawCommitItem items[64]; uint32_t n; } Commit;
typedef struct {
  Harness h;
  XnTmGame *g;               // NULL = the old engine alone
  Tm tm[NTM]; Surf s[SURFS];
  ExecFence *f[QUEUES]; uint64_t cell[QUEUES], val[QUEUES];
  ExecFence *x[QUEUES]; uint64_t xcell[QUEUES], xval[QUEUES];   // signaled by queue i, for the others
  uint32_t held;             // queues that stand behind a fence (their own, or that of another held queue)
  uint32_t root;             // ... behind their own
  Mask w[QUEUES + 1][QUEUES], r[QUEUES + 1][QUEUES];   // [a][b]: what is queued on b that nothing orders before the next work of a (QUEUES = the CPU)
  Mask ghost;                // parts whose newest bytes a removed surface may still have (texExportGpuRawRange does not name it)
  Mask edits[QUEUES];        // pages whose edit is queued there and may not have run
  Mask raw_held, export_held; // parts written by address, or exported, by work that is held
  uint32_t slot[SLOTS], spare[PAGES], nspare, gone[PAGES], ngone;   // pages as the game has asked for them
  void (*between)(void); Mask between_not;
  _Atomic int between_done;
  int release_fill, check_mapping;
  uint32_t raw_jobs, raw_parts;
  uint64_t left_out;
  void (*synced)(void);   // between a run's sync and its exports
  Kept *kept;
  pthread_mutex_t commit_mu; Commit *commits;
  uint64_t seed;
  uint32_t surfaces_made;
} World;
static World *W;
static uint32_t rnd(uint32_t n) { W->seed ^= W->seed << 13; W->seed ^= W->seed >> 7; W->seed ^= W->seed << 17; return (uint32_t)((W->seed >> 20) % n); }
static void *keep(size_t n) { Kept *k = calloc(1, sizeof *k + 16 + n); CHECK(k, "memory"); k->next = W->kept; W->kept = k; return (char *)k + 16; }
#define SAY(...) do { if (verbose) { printf("  %3u ", step_no); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t w_premap(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  const uint32_t k = texRemapExport(((World *)ctx)->h.tex, va, pages, n, jobs, max);
  if (k) atomic_fetch_add(&rows[ROW_PREMAP], 1);
  return k;
}
static uint32_t w_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {   // on_mem_mapped
  World *w = ctx;
  if (w->check_mapping) {
    ExecEditRange *v;
    CHECK(execPendingEdits(w->h.exec, 1, &v) == 1 && v[0].lo == VA + 2 * MEM_PAGE && v[0].hi == VA + 3 * MEM_PAGE,
          "the middle page must stay pending until the surface has seen the edit");
    free(v);
    w->check_mapping = 0;
  }
  uint32_t mine = 0;
  if (w->g && (mine = xnTmGameMapped(w->g, va, pages, n, jobs, max)) > max) return mine;
  const uint32_t nj = texMapped(w->h.tex, va, pages, n, jobs + mine, max - mine);
  if (w->g && nj <= max - mine) xnTmGameMappedDone(w->g);
  return mine + nj;
}
static void w_edit_queued(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n) { World *w = ctx; if (w->g) xnTmGameEditQueued(w->g, va, pages, n); }
static int w_acquire(void *ctx, uint64_t id, const ExecMap *maps, uint32_t n) {
  TexMapRange rv[64];
  CHECK(n <= 64, "maps");
  for (uint32_t i = 0; i < n; i++) rv[i] = (TexMapRange){.va = maps[i].va, .pages = maps[i].pages, .pad = 0};
  return texMapAcquire(((World *)ctx)->h.tex, id, rv, n);
}
static void w_release(void *ctx, uint64_t id) { texMapRelease(((World *)ctx)->h.tex, id); }
static void w_fault(void *ctx, const char *name, const char *detail) { atomic_fetch_add(&((World *)ctx)->h.dev.faults, 1u); fprintf(stderr, "EXEC FAULT: %s: %s\n", name ? name : "", detail ? detail : ""); }
static void w_ended(void *ctx, uint64_t ticket, int failed) {   // gfxDrainRawCommits
  World *w = ctx;
  Commit *ready = NULL;
  pthread_mutex_lock(&w->commit_mu);
  for (Commit **pp = &w->commits, *c; (c = *pp);) if (c->ticket == ticket) { *pp = c->next; c->next = ready; ready = c; } else pp = &c->next;
  pthread_mutex_unlock(&w->commit_mu);
  for (Commit *c = ready, *n; c; c = n) { n = c->next; if (!failed) texCommitGpuRawItems(w->h.tex, c->items, c->n); free(c); }
}
static void w_commit_on_submit(void *ctx, uint64_t ticket) {   // raw_commit_on_submit
  Commit *c = ctx;
  if (!ticket) { free(c); return; }
  c->ticket = ticket;
  pthread_mutex_lock(&W->commit_mu);
  c->next = W->commits; W->commits = c;
  pthread_mutex_unlock(&W->commit_mu);
}
static uint64_t w_executed(void *ctx) { return execExecutedArrival(((Harness *)ctx)->exec); }
static uint64_t w_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) { atomic_fetch_add(&rows[ROW_WAITED], 1); return execConvertSync(((World *)ctx)->h.exec, jobs, n); }

static void add_surface(uint32_t k, uint32_t slot) {
  Surf *s = &W->s[k];
  const TexDesc d = make_linear_desc(1024, SROWS);
  const ExecTextureDesc t = {80, 2, 1024, SROWS, 1, 1, 1, 1, 7};
  *s = (Surf){.va = VA + slot * MEM_PAGE, .m = cells(slot * 16, SROWS), .on = 1, .full_next = 1, .tex = execTexture(W->h.exec, &t)};
  add_tex(s->tex, 1024, SROWS, s->va);
  CHECK(texAdd(W->h.tex, &d, s->va, s->tex, 0, 2, &s->id) == TEX_OK, "the surface");   // 2: placed over memory that may be in use (gfx_resource.c, wr)
  if (W->g) g_xn_tm_ops->surface(W->g, s->id, s->va, SROWS * CELL);
  W->surfaces_made++;
}
typedef struct { ExecStream s; ExecOp op; ExecCopy c; _Atomic int done; } Mark;
static void mark_done(ExecStream *s, void *ctx) { (void)s; atomic_store(&((Mark *)ctx)->done, 1); }
// Everything that no fence holds has run.
static void settle(void) {
  Mark *m[QUEUES + 1]; uint32_t n = 0;
  for (uint32_t q = 0; q <= QUEUES; q++) {
    if (q < QUEUES && W->held >> q & 1) continue;
    Mark *k = m[n++] = keep(sizeof *k);
    k->op = (ExecOp){EXEC_OP_COPY, 0};
    k->c = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = VA + SCRATCH * MEM_PAGE, .to_va = VA + (SCRATCH + 1) * MEM_PAGE, .bytes = 64};
    k->s = (ExecStream){.version = EXEC_VERSION, .ops = &k->op, .nops = 1, .copies = &k->c, .ncopies = 1, .done = mark_done, .ctx = k};
    CHECK(execSubmit(W->h.exec, q, &k->s), "execSubmit");
  }
  for (uint32_t i = 0; i < n; i++) while (!atomic_load(&m[i]->done)) usleep(20);
  for (uint32_t q = 0; q < QUEUES; q++) if (!(W->held >> q & 1)) { for (uint32_t a = 0; a <= QUEUES; a++) W->w[a][q] = W->r[a][q] = 0; W->edits[q] = 0; }
  if (!W->held) {
    for (uint32_t i = 0; i < W->ngone; i++) W->spare[W->nspare++] = W->gone[i];
    W->ngone = 0; W->raw_held = W->export_held = 0;
    for (uint32_t k = 0; k < SURFS; k++) W->s[k].drawn_on = 0;
  }
}
static int claimed(uint64_t va, uint64_t bytes) { return texExportGpuRawRange(W->h.tex, va, bytes, NULL, 0) != 0; }
static Mask claims(void) { Mask m = 0; for (uint32_t p = 0; p < CELLS; p += 4) if (claimed(VA + p * CELL, PART)) m |= (Mask)15 << p; return m; }
// `all`: nothing is held and every surface's bytes were asked for.
static void look(int all) {
  pthread_mutex_lock(&V.mu);
  if (V.suspects) {
    for (uint32_t p = 0; p < PAGES; p++) for (uint32_t i = 0; i < WORDS; i++) {
      const uint32_t now = ((const uint32_t *)(const void *)V.mem->page_data[p])[i];
      if (now < V.over[p][i] && !V.older++) snprintf(V.what, sizeof V.what, "OLDER: a write-back left version %u over %u at page %u +%x", now, V.over[p][i], p, i * 4);
    }
    memset(V.over, 0, sizeof V.over); V.suspects = 0;
  }
  for (uint32_t p = 0; p < PAGES && !V.lost; p++) {
    const uint32_t *g = (const uint32_t *)(const void *)V.mem->page_data[p];
    if (!memcmp(g, V.truth[p], MEM_PAGE)) continue;
    uint32_t at = SLOTS;
    for (uint32_t s = 0; s < SLOTS; s++) if (V.mem->gpu_pages[s] == p) at = s;
    for (uint32_t i = 0; i < WORDS; i++) {
      if (g[i] == V.truth[p][i]) continue;
      if (!all && at < SLOTS && (claimed(VA + at * MEM_PAGE + i * 4 / PART * PART, PART) || W->ghost & BIT(at * 16 + i * 4 / CELL))) { i |= PART / 4 - 1; continue; }
      V.lost = 1;
      if (!V.older) snprintf(V.what, sizeof V.what, "LOST: page %u +%x (address slot %u) holds version %u, the newest is %u", p, i * 4, at, g[i], V.truth[p][i]);
      break;
    }
  }
  pthread_mutex_unlock(&V.mu);
}

// command lists
enum { K_COPY, K_DRAW, K_RAW, K_FILL, K_LABEL, K_READ };
typedef struct { int kind; uint32_t at, x, y, w, h; uint64_t va, bytes; } Cmd;   // at: which texture or surface
typedef struct { Cmd c[8]; uint32_t n; } CmdList;
typedef struct { uint32_t op, tm, surface; } Over;
typedef struct {
  ExecStream s; ExecOp op[8]; ExecCopy copy[8]; ExecLabel label[8];
  uint32_t into[NTM], ninto, written[SURFS], nwritten, activate[SURFS], nactivate; uint32_t seq, wseq[SURFS], wtold[SURFS], wop[SURFS], tseq[NTM]; Over over[8 * SURFS]; uint32_t nover; uint64_t at;
} Blob;
static int tm_over(uint32_t s, uint32_t t) { return g_xn_tm_ops->over(W->g, W->s[s].id, W->tm[t].id); }
static Blob *record(const CmdList *l) {   // gfx_cmdlist.c: the copies, wrote(), tmOver()
  Blob *b = keep(sizeof *b);
  for (uint32_t i = 0; i < l->n; i++) {
    const Cmd *c = &l->c[i];
    if (c->kind == K_LABEL) { b->op[i] = (ExecOp){EXEC_OP_LABEL, b->s.nlabels}; b->label[b->s.nlabels++] = (ExecLabel){.va = c->va, .value = 1, .bytes = (uint32_t)c->bytes}; continue; }
    b->op[i] = (ExecOp){EXEC_OP_COPY, b->s.ncopies};
    ExecCopy *e = &b->copy[b->s.ncopies++];
    if (c->kind == K_COPY || c->kind == K_DRAW)
      *e = (ExecCopy){.kind = EXEC_COPY_TO_TEXTURE, .to_texture = c->kind == K_COPY ? W->tm[c->at].tex : W->s[c->at].tex, .from_va = VA + SCRATCH * MEM_PAGE, .bytes = (uint64_t)c->w * c->h * 4, .row_bytes = c->w * 4, .to_origin = {c->x, c->y, 0}, .size = {c->w, c->h, 1}};
    if (c->kind == K_RAW) *e = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = VA + SCRATCH * MEM_PAGE, .to_va = c->va, .bytes = c->bytes};
    if (c->kind == K_FILL) *e = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = c->va, .bytes = c->bytes};
    if (c->kind == K_READ) *e = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = c->va, .to_va = VA + (SCRATCH + 2) * MEM_PAGE, .bytes = c->bytes};
    if (c->kind == K_DRAW) {
      uint32_t k = 0;
      while (k < b->nwritten && b->written[k] != c->at) k++;
      if (k == b->nwritten) b->written[b->nwritten++] = c->at;
      b->wseq[k] = ++b->seq; b->wop[k] = i;
    }
    if (c->kind == K_COPY && W->g) {
      uint32_t t = 0;
      while (t < b->ninto && b->into[t] != W->tm[c->at].id) t++;
      const uint32_t seen = t < b->ninto ? b->tseq[t] : 0;
      for (uint32_t k = 0; k < b->nwritten; k++) if (b->wseq[k] > seen && tm_over(b->written[k], c->at)) {   // for each texture over it, though it is marked once
        b->over[b->nover++] = (Over){i, c->at, b->wseq[k] > b->wtold[k] ? b->written[k] : UINT32_MAX};
        b->wtold[k] = b->wseq[k];
      }
      if (t == b->ninto) b->into[b->ninto++] = W->tm[c->at].id;
      b->tseq[t] = b->seq;
    }
  }
  b->s.version = EXEC_VERSION; b->s.nops = l->n; b->s.ops = b->op; b->s.copies = b->copy; b->s.labels = b->label;
  return b;
}
// An aliasing barrier: what the memory holds is undefined from here on, until the surface is drawn. (The list draws all of it)
static void undefined_now(const Surf *s) {
  settle();
  pthread_mutex_lock(&V.mu);
  for (uint64_t a = s->va; a < s->va + SROWS * CELL; a += 4) {
    uint32_t *truth, *g = word(a, &truth);
    if (!g) continue;
    uint32_t *o = &V.over[0][0] + (truth - &V.truth[0][0]);   // a suspect that all that ran has made good is no fault for being emptied now
    if (*g >= *o) *o = 0;
    *g = *truth = 0;
  }
  pthread_mutex_unlock(&V.mu);
}
typedef struct {
  const uint32_t *bw;
  uint32_t nbw, n;
  GpuConvertJob jobs[256];
  Commit *c;
} RawRead;
static void raw_piece(void *ctx, uint64_t va, uint64_t bytes) {
  RawRead *r = ctx;
  r->n += texExportGpuRawRange(W->h.tex, va, bytes, r->jobs + r->n, 256 - r->n);
  CHECK(r->n <= 256, "jobs");
  for (uint32_t k = 0; k < r->nbw; k++) {
    const uint32_t from = r->n, got = texJobsRange(W->h.tex, W->s[r->bw[k]].id, va, va + bytes, 1, r->jobs + from, 256 - from);
    CHECK(got <= 256 - from, "jobs");
    for (uint32_t m = 0; m < got; m++) {
      const GpuConvertJob j = r->jobs[from + m];
      int dup = 0;
      for (uint32_t p = 0; p < r->n && !dup; p++) dup = gfx_raw_job_same(&r->jobs[p], &j);
      if (!dup) r->jobs[r->n++] = j;
    }
  }
  Commit *c = r->c;
  c->n += texSnapshotGpuRawRange(W->h.tex, va, bytes, c->items + c->n, 64 - c->n);
  CHECK(c->n <= 64, "parts");
}
static void raw_reads(Blob *b, uint32_t q, const uint32_t *bw, uint32_t nbw) {
  Commit *c = calloc(1, sizeof *c);
  CHECK(c, "memory");
  RawRead r = {.bw = bw, .nbw = nbw, .c = c};
  ExecEditRange *edits = NULL;
  const uint32_t n = planted == IGNORE_EDITS ? 0 : execPendingEdits(W->h.exec, q, &edits);
  for (uint32_t i = 0; i < b->s.ncopies; i++) {
    const ExecCopy *e = &b->copy[i];
    W->left_out += gfx_raw_unedited(edits, n, e->from_va, e->bytes, raw_piece, &r);
  }
  free(edits);
  W->raw_jobs = r.n;
  W->raw_parts = c->n;
  if (!r.n) { free(c); return; }
  atomic_fetch_add(&rows[ROW_RAW_EXPORT], 1);
  if (!c->n) { free(c); c = NULL; }
  execConvertAsyncOnQueue(W->h.exec, q, r.jobs, r.n, c ? w_commit_on_submit : NULL, c);
}
static void raw_report(Blob *l, uint32_t nops, uint64_t at, int held) {
  for (uint32_t k = 0; k < nops; k++) {
    XnCohWrote later[SURFS];
    TexRawWrite w = {.at = at, .later = later};
    if (l->op[k].op == EXEC_OP_LABEL) w.va = l->label[l->op[k].at].va, w.bytes = l->label[l->op[k].at].bytes;
    else w.va = l->copy[l->op[k].at].to_va, w.bytes = l->copy[l->op[k].at].bytes;
    if (!w.va) continue;
    for (uint32_t m = 0; m < l->nwritten; m++) if (l->wop[m] > k) later[w.nlater++] = (XnCohWrote){.tex = W->s[l->written[m]].id};
    texRawWrote(W->h.tex, &w, held);
  }
}
static int raw_range(const Blob *l, uint32_t k, uint64_t *va, uint64_t *n) {
  const ExecOp op = l->op[k];
  *va = op.op == EXEC_OP_LABEL ? l->label[op.at].va : l->copy[op.at].to_va; *n = op.op == EXEC_OP_LABEL ? l->label[op.at].bytes : l->copy[op.at].bytes;
  return *va != 0;
}
static int drawn_behind(Blob *const *b, uint32_t j, uint32_t end, uint32_t k) {
  for (uint32_t m = 0; m < b[j]->nwritten; m++) if (b[j]->wop[m] > k) return 1;
  while (++j < end) if (b[j]->nwritten) return 1;
  return 0;
}
static uint32_t raw_next(Blob *l, const XnCohWrote *dr, uint32_t ndr, uint32_t from, uint32_t to) {
  uint64_t va, n;
  for (uint32_t k = from; k < to; k++) {
    if (!raw_range(l, k, &va, &n) || !drawn_behind(&l, 0, 1, k) || !texRawUploads(W->h.tex, va, n, TEX_RAW_HELD, dr, ndr, NULL, 0)) continue;
    while (k + 1 < to && raw_range(l, k + 1, &va, &n)) k++;
    return k + 1;
  }
  return to;
}
static void raw_uploads(uint32_t q, Blob *const *b, uint32_t j, uint32_t end, const XnCohWrote *dr, uint32_t ndr, uint32_t from, uint32_t to) {
  GpuConvertJob up[256]; uint32_t nup = 0; uint64_t va, n;
  const int held = execQueueWaits(W->h.exec, q);
  for (uint32_t k = from; k < to; k++) {
    if (!raw_range(b[j], k, &va, &n) || (!held && !drawn_behind(b, j, end, k))) continue;
    nup += texRawUploads(W->h.tex, va, n, held ? TEX_RAW_HELD : 0, dr, ndr, up + nup, 256 - nup);
    CHECK(nup <= 256, "room");
  }
  if (nup) { atomic_fetch_add(&rows[ROW_RAW_UP], 1); execConvertAsyncOnQueue(W->h.exec, q, up, nup, NULL, NULL); }
}
static void *between_thread(void *ctx) {
  World *w = ctx;
  w->between();
  atomic_store(&w->between_done, 1);
  return NULL;
}
static void between(pthread_t *thread) {
  XnTmGameStats st;
  xnTmGameStatsGet(W->g, &st);
  const uint64_t waits = st.sync_waits;
  atomic_store(&W->between_done, 0);
  CHECK(!pthread_create(thread, NULL, between_thread, W), "pthread_create");
  // Give the sync the whole gap. It either reaches the mutex or finishes (the planted fault).
  while (!atomic_load(&W->between_done)) {
    xnTmGameStatsGet(W->g, &st);
    if (st.sync_waits != waits) break;
    usleep(20);
  }
}
static void run_lists(uint32_t q, Blob **b, uint32_t n) {   // execute()
  const XnTmOps *o = g_xn_tm_ops;
  XnTmGame *g = W->g;
  Exec *e = W->h.exec;
  for (uint32_t i = 0, end; i < n; i = end) {
    for (end = i + 1; end < n; end++) {
      if (b[end]->nactivate) break;
      int behind = 0, drawn = 0;   // reads_behind_write
      for (uint32_t j = i; j < end; j++) drawn |= b[j]->nwritten != 0;
      for (uint32_t j = i; j < end; j++) for (uint32_t k = 0; k < b[j]->s.nops; k++) {
        const ExecOp op = b[j]->op[k];
        const uint64_t va = op.op == EXEC_OP_LABEL ? b[j]->label[op.at].va : b[j]->copy[op.at].to_va, n = op.op == EXEC_OP_LABEL ? b[j]->label[op.at].bytes : b[j]->copy[op.at].bytes;
        const uint64_t lo = va & ~0x3fffull, hi = (va + n + 0x3fff) & ~0x3fffull;
        for (uint32_t c = 0; va && c < b[end]->s.ncopies; c++)
          behind |= b[end]->copy[c].from_va < hi && b[end]->copy[c].from_va + b[end]->copy[c].bytes > lo && (drawn || texSurfaceNewer(W->h.tex, lo, hi - lo));
      }
      if (behind) break;
      int over = 0;   // tm_copies_over
      if (g) for (uint32_t j = i; j < end; j++) for (uint32_t k = 0; k < b[j]->nwritten; k++) for (uint32_t t = 0; t < NTM; t++)
        for (uint32_t m = 0; m < b[end]->ninto; m++) over |= W->tm[t].id == b[end]->into[m] && tm_over(b[j]->written[k], t);
      if (over) break;
    }
    for (uint32_t k = 0; k < b[i]->nactivate; k++) undefined_now(&W->s[b[i]->activate[k]]);
    for (uint32_t k = 0; k < b[i]->nactivate; k++) texActivate(W->h.tex, W->s[b[i]->activate[k]].id);
    sync_tex(&W->h);
    if (W->synced) W->synced();
    if (g) { for (uint32_t j = i; j < end; j++) o->hold(g, b[j]->into, b[j]->ninto); o->sync(g); }
    if (W->release_fill) { W->release_fill = 0; execGate(e, 0); settle(); }
    uint32_t bw[8], nbw = 0;
    XnCohWrote dr[3 * SURFS]; uint32_t ndr = 0;
    for (uint32_t j = i; j < end; j++) for (uint32_t k = 0; k < b[j]->nwritten; k++) { CHECK(ndr < 3 * SURFS, "room"); dr[ndr++] = (XnCohWrote){.tex = W->s[b[j]->written[k]].id}; }
    execBatchBegin(e);
    for (uint32_t j = i; j < end; j++) {
      Blob *l = b[j];
      raw_reads(l, q, bw, nbw);
      for (uint32_t from = 0, over = 0; from < l->s.nops;) {
        uint32_t to = l->s.nops;
        if (g && over < l->nover && l->over[over].op <= from) {
          const uint32_t first = over;
          for (; over < l->nover && l->over[over].op <= from; over++) {
            if (l->over[over].surface == UINT32_MAX) continue;
            const uint64_t at = execArrivalEpoch(e);
            texGpuWroteArea(W->h.tex, W->s[l->over[over].surface].id, NULL, 1, at);
            o->surface_wrote(g, EXEC_MAINT_QUEUE, W->s[l->over[over].surface].id, at);
          }
          if (!execQueueWaits(e, q)) raw_report(l, from, execArrivalEpoch(e), 0);
          for (uint32_t m = first; m < over; m++) o->home(g, W->tm[l->over[m].tm].id, UINT32_MAX);
          o->sync(g);
        }
        if (g && over < l->nover && l->over[over].op < to) to = l->over[over].op;
        if (g && l->ninto) to = o->copied_next(g, l->into, l->ninto, &l->s, from, to);
        to = raw_next(l, dr, ndr, from, to);
        ExecStream *s = keep(sizeof *s);
        *s = l->s; s->ops += from; s->nops = to - from;
        if (g && l->ninto && planted != NO_COPY_LOCK) o->copied_begin(g);
        CHECK(execSubmit(e, q, s), "execSubmit");
        if (g && l->ninto) {
          pthread_t thread;
          if (W->between) between(&thread);
          if (planted == NO_COPY_LOCK) o->copied_begin(g);   // leave the gap open, still pair the unlock
          o->copied_into(g, q, l->into, l->ninto, &l->s, from, to);
          if (W->between) CHECK(!pthread_join(thread, NULL), "pthread_join");
          for (uint32_t k = from; k < to; k++) if (l->op[k].op == EXEC_OP_COPY) for (uint32_t t = 0; t < NTM; t++) if (l->copy[l->op[k].at].to_texture == W->tm[t].tex) { atomic_fetch_add(&rows[ROW_COPIED], 1); break; }
        }
        raw_uploads(q, b, j, end, dr, ndr, from, to);
        from = to;
      }
      l->at = execArrivalEpoch(e);
      for (uint32_t k = 0; k < l->nwritten; k++) { uint32_t m = 0; while (m < nbw && bw[m] != l->written[k]) m++; if (m == nbw) bw[nbw++] = l->written[k]; }
    }
    for (uint32_t j = i; j < end; j++) for (uint32_t k = 0; k < b[j]->nwritten; k++) if (!b[j]->nover || b[j]->wtold[k] != b[j]->wseq[k]) {   // written_over
      const TexId id = W->s[b[j]->written[k]].id;
      texGpuWroteArea(W->h.tex, id, NULL, 1, b[j]->at);
      if (g) o->surface_wrote(g, EXEC_MAINT_QUEUE, id, b[j]->at);
    }
    if (g) for (uint32_t j = i; j < end; j++) {   // tm_report
      Blob *l = b[j];
      for (uint32_t k = 0; k < l->s.ncopies; k++) if (l->copy[k].to_va) o->wrote(g, q, l->copy[k].to_va, l->copy[k].bytes, XN_TM_W_RAW, l->at);
      for (uint32_t k = 0; k < l->s.nlabels; k++) o->wrote(g, q, l->label[k].va, l->label[k].bytes, XN_TM_W_RAW, l->at);
      if (execQueueWaits(e, q)) for (uint32_t k = 0; k < l->nwritten; k++) o->surface_wrote(g, q, W->s[l->written[k]].id, l->at);
      if (l->ninto) o->copied(g, q, l->into, l->ninto, &l->s, l->at);
    }
    execBatchEnd(e);
    if (g) for (uint32_t j = i; j < end; j++) o->let_go(g, b[j]->into, b[j]->ninto);
    for (uint32_t j = i; j < end; j++) {
      Blob *l = b[j];
      raw_report(l, l->s.nops, l->at, execQueueWaits(e, q));
    }
  }
}

// what the game may do, and the open faults
static Mask cmd_writes(const Cmd *c) {
  if (c->kind == K_READ) return 0;
  if (c->kind == K_DRAW) return cells((uint32_t)((W->s[c->at].va - VA) / CELL) + c->y, c->h);
  Mask m = 0;
  if (c->kind == K_COPY) { for (uint32_t y = c->y; y < c->y + c->h; y++) for (uint32_t x = c->x; x < c->x + c->w; x++) m |= BIT((W->tm[c->at].va - VA) / CELL + tm_at[y * 256 + x] / 1024); return m; }
  return cells((uint32_t)((c->va - VA) / CELL), (uint32_t)((c->va % CELL + c->bytes + CELL - 1) / CELL));
}
static Mask cmd_reads(const Cmd *c) { return c->kind == K_READ ? cells((uint32_t)((c->va - VA) / CELL), (uint32_t)(c->bytes / CELL)) : 0; }
static int legal(uint32_t who, Mask w, Mask r) {
  for (uint32_t q = 0; q < QUEUES; q++) if (q != who && ((W->w[who][q] & (w | r)) || (W->r[who][q] & w))) return 0;
  return 1;
}
static void queued(uint32_t q, Mask w, Mask r) { for (uint32_t a = 0; a <= QUEUES; a++) if (a != q) { W->w[a][q] |= w; W->r[a][q] |= r; } }
static Mask draws_held(uint32_t but) { Mask m = 0; for (uint32_t k = 0; k < SURFS; k++) if (W->s[k].on && W->s[k].drawn_on & ~but) m |= W->s[k].m; return m; }
static Mask surfaces(void) { Mask m = 0; for (uint32_t k = 0; k < SURFS; k++) if (W->s[k].on) m |= W->s[k].m; return m; }
// Somebody will wait for the bytes of the surfaces on these cells.
static int may_wait(Mask m) { return allow & HELD_DRAW || !(parts_of(m) & draws_held(0)); }
static int may_store(Mask w) { return allow & HELD_EXPORT || !(parts_of(w) & W->export_held); }

static Cmd some_range(int kind) {
  const uint32_t c = rnd(CELLS), room = CELLS - c, n = 1 + rnd(room < 6 ? room : 6);
  Cmd k = {.kind = kind, .va = VA + c * CELL, .bytes = n * CELL};
  if (kind == K_LABEL) k.va += rnd(CELL / 8) * 8, k.bytes = 8;
  else if (kind != K_READ && !rnd(3)) { const uint32_t cut = rnd(CELL / 256) * 256; k.va += cut; k.bytes -= cut; }
  return k;
}
static Cmd some_copy(void) {
  Cmd c = {.kind = K_COPY, .at = rnd(NTM)};
  if (rnd(2)) c.x = rnd(8) * 32, c.y = rnd(8) * 32, c.w = 32 * (1 + rnd((256 - c.x) / 32)), c.h = 32 * (1 + rnd((256 - c.y) / 32));
  else c.x = rnd(256), c.y = rnd(256), c.w = 1 + rnd(256 - c.x < 40 ? 256 - c.x : 40), c.h = 1 + rnd(256 - c.y < 40 ? 256 - c.y : 40);
  return c;
}
static void store_now(uint32_t c) {
  Mem *m = &W->h.mem;
  const uint64_t va = VA + c * CELL;
  const uint32_t pg = memGpuPageAt(m, va), part = va >> 14 & 3;
  if (pg >= PAGES) return;
  CHECK(mock_mem_fault(m, pg, part, MEM_W, va, CELL, 0) >= 1, "touch");
  if (atomic_load(&armed[pg]) >> part & 1) atomic_fetch_and(&armed[pg], ~(xnTmTouch(xnTmGameOwner(W->g), pg, part) | 1u << part));
  pthread_mutex_lock(&V.mu); store(va, CELL, ++V.last); pthread_mutex_unlock(&V.mu);
  SAY("  between: the CPU stores to cell %u", c);
}
static void between_sync(void) {
  atomic_fetch_add(&rows[ROW_BETWEEN], 1);
  // The CPU may store to other bytes of the part that the list does not touch. Not to a surface's memory: a run's draws and writes
  // by address are told to the coherence code only when all its lists are queued, and a store before that ends or takes home the wrong claim.
  const uint32_t c = rnd(CELLS);
  if (legal(CPU, BIT(c), 0) && !(BIT(c) & W->between_not) && may_wait(BIT(c)) && may_store(BIT(c)) &&
      (allow & STORE_IN_GAP || (!(BIT(c) & surfaces()) && !texSurfaceNewer(W->h.tex, (VA + c * CELL) & ~0x3fffull, PART)))) store_now(c);   // a removed surface can have a claim too
  if (rnd(2)) xnTmGameEarly(W->g); else { uint64_t lo = 0, hi = 0; xnTmGameFence(W->g, 0, &lo, &hi); }
}

static void cpu(uint32_t cell, uint32_t n, int write, uint32_t cut) {
  Mem *m = &W->h.mem;
  settle(); look(0);
  W->ghost &= ~parts_of(cells(cell, n));
  atomic_fetch_add(&rows[ROW_CPU], 1);
  uint64_t va = VA + cell * CELL + cut, end = VA + (cell + n) * CELL;
  for (uint64_t to; va < end; va = to) {
    to = (va | (PART - 1)) + 1;
    if (to > end) to = end;
    const uint32_t pg = memGpuPageAt(m, va), part = va >> 14 & 3;
    if (pg >= PAGES) continue;
    CHECK(mock_mem_fault(m, pg, part, write ? MEM_W : MEM_R, va, (uint32_t)(to - va), 0) >= 1, "touch");
    if (!write) continue;
    if (W->g) xnTmGameLoaded(W->g, va, to - va);   // as if DirectStorage stored it
    if (W->g && atomic_load(&armed[pg]) >> part & 1) atomic_fetch_and(&armed[pg], ~(xnTmTouch(xnTmGameOwner(W->g), pg, part) | 1u << part));
    pthread_mutex_lock(&V.mu); store(va, to - va, ++V.last); pthread_mutex_unlock(&V.mu);
  }
}
static void map_slots(uint32_t q, uint32_t s, uint32_t n) {
  struct { ExecStream s; ExecOp op; ExecMap m; uint32_t pages[4]; } *e = keep(sizeof *e);
  memcpy(e->pages, W->slot + s, n * sizeof *e->pages);
  e->op = (ExecOp){EXEC_OP_MAP, 0};
  e->m = (ExecMap){VA + s * MEM_PAGE, 0, n};
  e->s = (ExecStream){.version = EXEC_VERSION, .ops = &e->op, .nops = 1, .maps = &e->m, .nmaps = 1, .page_list = e->pages, .npage_list = n};
  CHECK(execSubmit(W->h.exec, q, &e->s), "execSubmit");
}
static void edit(uint32_t q, uint32_t s, uint32_t n, int unmap) {
  for (uint32_t i = 0; i < n; i++) {
    if (W->slot[s + i] < PAGES) W->gone[W->ngone++] = W->slot[s + i];
    W->slot[s + i] = unmap ? MEM_NONE : W->spare[--W->nspare];
  }
  map_slots(q, s, n);
}
static void hold(uint32_t q) { execWait(W->h.exec, q, W->f[q], ++W->val[q]); W->held |= 1u << q; W->root |= 1u << q; }
static void let_all_go(void) {
  for (uint32_t q = 0; q < QUEUES; q++) if (W->root >> q & 1) execFenceSet(W->f[q], W->val[q]);
  W->held = W->root = 0;
}
static Mask unmapped(void) { Mask m = 0; for (uint32_t s = 0; s < SLOTS; s++) if (W->slot[s] >= PAGES) m |= cells(s * 16, 16); return m; }

// --shrink: the same choices again with some of them left out. A point is a step (0), a command of its lists (1 + list * 8 + n), what follows
// the lists (62), or the look behind the step (63). Each has the random number it had in the whole order, whatever is missing before it.
enum { POINTS = 64 * 64 };
static struct { int on; uint64_t seed[POINTS]; uint8_t seen[POINTS], out[POINTS]; } Sh;
static int left_out(uint32_t k) {
  if (!Sh.on) return 0;
  const uint32_t i = step_no * 64 + k;
  CHECK(i < POINTS, "too many steps");
  if (Sh.on == 1) { Sh.seed[i] = W->seed; Sh.seen[i] = 1; }
  else if (Sh.seen[i]) W->seed = Sh.seed[i];
  return Sh.out[i];
}

static int lists_step(void) {
  const uint32_t q = rnd(QUEUES), nl = 1 + rnd(3);
  const int held = W->held >> q & 1;
  CmdList l[3] = {0}; Blob *b[3]; uint32_t act[3];
  Mask w = 0, r = 0, raw = 0, drawn = 0, copied = 0, wait = 0;
  const Mask none = unmapped();
  int dirty[SURFS];   // somebody else had the surface's bytes
  for (uint32_t s = 0; s < SURFS; s++) dirty[s] = W->s[s].full_next;
  uint32_t n = 0;
  for (uint32_t i = 0; i < nl; i++) {
    act[i] = SURFS;
    for (uint32_t k = 0, nk = 1 + rnd(4); k < nk; k++) {
      const int out = left_out(1 + i * 8 + k);
      const uint32_t what = rnd(10);
      Cmd c;
      if (what < 4 && W->g) c = some_copy();
      else if (what < 6) {
        const uint32_t s = rnd(SURFS);
        if (!W->s[s].on) continue;
        c = (Cmd){.kind = K_DRAW, .at = s, .w = 1024, .h = SROWS};
        const int whole = dirty[s];   // an aliasing barrier, then all of it is drawn
        if (whole && (l[i].n || !may_wait(W->s[s].m) || (held && !(allow & HELD_DRAW)))) continue;
        if (!whole) c.y = rnd(SROWS), c.h = 1 + rnd(SROWS - c.y);
        if (!legal(q, W->s[s].m, 0) || W->s[s].m & none) continue;   // a draw may read all of it
      } else c = some_range(what == 6 ? K_RAW : what == 7 ? K_FILL : what == 8 ? K_LABEL : K_READ);
      if (out) continue;
      const Mask cw = cmd_writes(&c), cr = cmd_reads(&c);
      if (!legal(q, cw, cr) || (cw | cr) & none) continue;
      if (c.kind != K_READ && !may_store(cw)) continue;
      if (c.kind != K_READ && !(allow & HELD_EXPORT) && parts_of(cw) & parts_of(r)) continue;
      const Mask edits = W->edits[0] | W->edits[1] | W->edits[2];
      if (c.kind != K_READ && c.kind != K_DRAW && c.kind != K_COPY && !(allow & WRITE_BEHIND_EDIT) && parts_of(cw) & surfaces() & edits) continue;
      if ((c.kind == K_DRAW ? W->s[c.at].m : c.kind == K_COPY ? parts_of(cw) & surfaces() : 0) & edits && !(allow & WRITE_BEHIND_EDIT)) continue;
      if (c.kind == K_COPY) {
        const Mask m = W->tm[c.at].m;
        if (m & none || !may_wait(m) || (held && !(allow & HELD_DRAW) && m & drawn)) continue;   // its hold waits for the surfaces under it
        copied |= cw; wait |= m;
        if (!(allow & STALE_DRAW)) for (uint32_t s = 0; s < SURFS; s++) if (W->s[s].m & m) dirty[s] = 1;
      }
      if (c.kind == K_RAW || c.kind == K_FILL || c.kind == K_LABEL) {
        raw |= parts_of(cw);
      }
      if (c.kind == K_DRAW) {
        if (!(allow & HELD_DRAW) && held && W->s[c.at].m & wait) continue;
        if (dirty[c.at]) act[i] = c.at;
        dirty[c.at] = 0;
        for (uint32_t o = 0; o < SURFS; o++) if (o != c.at && W->s[o].m & W->s[c.at].m) dirty[o] = 1;
        drawn |= W->s[c.at].m;
      }
      if (c.kind == K_READ && !(allow & HELD_DRAW) && parts_of(cr) & draws_held(1u << q)) continue;   // the export ends the claim
      if (c.kind == K_READ && !(allow & HELD_EXPORT)) {
        if (parts_of(cr) & (raw | parts_of(copied | (w & ~drawn)))) continue;   // the export runs in front of the list
      }
      w |= cw; r |= cr;
      l[i].c[l[i].n++] = c;
      if (verbose) printf("  %3u queue %u%s list %u: %s %u  %x,%x %ux%u  %llx+%llx\n", step_no, q, held ? " (held)" : "", i, (const char *[]){"copy into texture", "draw surface", "raw copy", "fill", "label", "raw read"}[c.kind], c.at, c.x, c.y, c.w, c.h, c.va ? (unsigned long long)(c.va - VA) : 0, (unsigned long long)c.bytes), printf("%s", c.kind == K_DRAW ? act[i] == c.at ? "      (all of it, behind an aliasing barrier)\n" : "" : "");
    }
  }
  for (uint32_t i = 0; i < nl; i++) if (l[i].n) {
    b[n] = record(&l[i]);
    if (act[i] < SURFS) b[n]->activate[b[n]->nactivate++] = act[i];
    n++;
  }
  if (!n) return 0;
  const int alone = left_out(62);
  W->between_not = w | r;
  W->ghost &= ~wait;
  for (uint32_t i = 0; i < nl; i++) if (l[i].n && act[i] < SURFS) W->ghost &= ~W->s[act[i]].m;
  W->between = W->g && !rnd(3) && !alone ? between_sync : NULL;
  for (uint32_t s = 0; s < SURFS; s++) W->s[s].full_next = dirty[s];
  run_lists(q, b, n);
  W->between = NULL;
  queued(q, w, r);
  if (held) { W->raw_held |= raw | parts_of(copied); if (r) W->export_held |= parts_of(r); }
  for (uint32_t s = 0; s < SURFS; s++) if (held && drawn & W->s[s].m) for (uint32_t i = 0; i < nl; i++) for (uint32_t k = 0; k < l[i].n; k++) if (l[i].c[k].kind == K_DRAW && l[i].c[k].at == s) W->s[s].drawn_on |= 1u << q;
  return 1;
}
static void step(void) {
  const XnTmOps *o = g_xn_tm_ops;
  const uint32_t what = rnd(100);
  if (what < 50) { lists_step(); }
  else if (what < 66) {
    const uint32_t c = rnd(CELLS), room = CELLS - c, n = 1 + rnd(room < 8 ? room : 8);
    const int write = rnd(3) != 0;
    const Mask m = cells(c, n);
    if (!legal(CPU, write ? m : 0, write ? 0 : m) || !may_wait(m) || (write && !may_store(m))) return;
    const uint32_t cut = n > 1 || rnd(2) ? rnd(16) * 256 : 0;
    SAY("CPU %s cells %u+%u from +%x", write ? "write" : "read", c, n, cut);
    cpu(c, n, write, cut);
  } else if (what < 74) {
    const uint32_t q = rnd(QUEUES), s = rnd(SLOTS), n = 1 + rnd(SLOTS - s < 3 ? SLOTS - s : 3);
    const Mask m = cells(s * 16, n * 16);
    if (W->nspare < n + 1 || !legal(q, m, m)) return;
    if (!(allow & HELD_DRAW) && m & draws_held(1u << q)) return;
    if (!(allow & REMOVED_THEN_EDIT) && m & W->ghost) return;
    const int unmap = !rnd(4);
    SAY("queue %u%s: pages %u+%u %s", q, W->held >> q & 1 ? " (held)" : "", s, n, unmap ? "unmapped" : "replaced");
    queued(q, m, m);
    W->edits[q] |= m;
    edit(q, s, n, unmap);
  } else if (what < 80) {
    const uint32_t q = rnd(QUEUES);
    if (W->held >> q & 1) return;
    SAY("queue %u waits for a fence", q);
    settle(); hold(q);
  } else if (what < 85) { SAY("all fences are signaled"); let_all_go(); }
  else if (what < 89) {   // a fence between two queues
    const uint32_t a = rnd(QUEUES), b = rnd(QUEUES);
    if (a == b) return;
    SAY("queue %u waits for queue %u", b, a);
    execSignal(W->h.exec, a, W->x[a], ++W->xval[a]);
    execWait(W->h.exec, b, W->x[a], W->xval[a]);
    if (W->held >> a & 1) W->held |= 1u << b;
    W->w[b][a] = W->r[b][a] = 0;
    for (uint32_t k = 0; k < QUEUES; k++) if (k != b) W->w[b][k] &= W->w[a][k], W->r[b][k] &= W->r[a][k];
  } else if (what < 95 && W->g) {
    const uint32_t t = rnd(NTM);
    if (!may_wait(W->tm[t].m)) return;
    settle();
    atomic_store(&no_visitor, !rnd(4));
    SAY("a view of texture %u is made%s", t, no_visitor ? ", without a visitor" : "");
    atomic_fetch_add(&rows[ROW_HOME], 1);
    const Mask ghost = W->ghost;
    int home = 1;
    if (rnd(2)) o->home(W->g, W->tm[t].id, 1);   // its only level, as a view names it: HOME_ASYNC is for views
    else {   // CopyDescriptors brings nothing home when nothing else of the texture is out of date (home_with_cpu)
      home = 0;
      const uint32_t d[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7 + t, 1, ~(7 + t), 0};
      o->row(W->g, 7 + t, 1, W->tm[t].id);
      (void)o->name(W->g, d, 1);
      o->sync_words(W->g, d, 1);
    }
    atomic_store(&no_visitor, 0);
    W->ghost = home ? ghost & ~W->tm[t].m : ghost;
    if (!(allow & STALE_DRAW)) for (uint32_t s = 0; s < SURFS; s++) if (W->s[s].m & W->tm[t].m) W->s[s].full_next = 1;
  } else {
    const uint32_t k = rnd(SURFS);
    Surf *s = &W->s[k];
    if (!s->on || W->surfaces_made > 200) return;
    if (!legal(CPU, s->m, s->m)) return;
    settle();
    uint32_t slot = rnd(SLOTS - 2);
    if (W->s[!k].va == VA + slot * MEM_PAGE) slot = (slot + 1) % (SLOTS - 2);   // the same surface twice is one texture (texJoin)
    const Mask to = cells(slot * 16, SROWS);
    if (!may_wait(to | s->m) || !legal(CPU, to, to) || s->drawn_on) return;
    SAY("surface %u is removed, a new one made at page %u", k, slot);
    atomic_fetch_add(&rows[ROW_REMOVED], 1);
    W->ghost |= claims() & s->m;
    texRemove(W->h.tex, s->id, 0);
    s->on = 0;
    add_surface(k, slot);
    W->ghost &= ~to;
    for (uint32_t i = 0; i < SURFS; i++) if (i != k && W->s[i].m & s->m) W->s[i].full_next = 1;
  }
}

typedef struct { const char *name; uint32_t v; } Named;
static void begin(uint64_t seed, int with_new) {
  W = calloc(1, sizeof *W);
  CHECK(W, "memory");
  Harness *h = &W->h;
  mock_mem_init(&h->mem);
  pthread_mutex_init(&h->dev.mu, NULL); pthread_cond_init(&h->dev.cv, NULL); pthread_mutex_init(&W->commit_mu, NULL);
  h->dev.mem = V.mem = &h->mem;
  V.last = V.ntex = V.older = V.lost = 0; V.what[0] = 0;
  V.watch_page = V.wrong_export = V.check_reads = V.reads = V.stale_reads = 0;
  memset(V.truth, 0, sizeof V.truth); memset(V.over, 0, sizeof V.over); V.suspects = 0; memset(armed, 0, sizeof armed);
  W->seed = seed * 0x9e3779b97f4a7c15ull | 1;
  for (int i = 0; i < 4; i++) (void)rnd(2);
  for (uint32_t p = 0; p < PAGES; p++) { const uint32_t v = ++V.last; for (uint32_t i = 0; i < WORDS; i++) ((uint32_t *)(void *)h->mem.page_data[p])[i] = V.truth[p][i] = v; }
  for (uint32_t s = 0; s < SLOTS; s++) W->slot[s] = s;
  for (uint32_t p = SLOTS; p < PAGES; p++) W->spare[W->nspare++] = p;
  m_saw_jobs = w_jobs; m_saw_ops = w_ops;
  CHECK((h->tex = texCreate(&h->mem)), "texCreate");
  const ExecDev dev = {.self = &h->dev, .queue = (void *)0x1, .hw_queues = 1, .begin = m_begin, .sync_hw = m_sync_hw, .jobs = m_jobs, .ops = m_ops, .present = m_present, .commit = m_commit,
    .commit_checked = m_commit_checked, .abort_ticket = m_abort_ticket, .post = m_post, .show = m_show, .present2 = m_present2, .show2 = m_show2, .drop = m_drop, .row = m_row, .read = m_read,
    .read_out = m_read_out, .faults = m_faults, .cancel_maps = m_cancel_maps, .destroy = m_destroy};
  const ExecConfig cfg = {.queues = 4, .view_rows = 64, .sampler_rows = 16, .fault = w_fault, .ended = w_ended, .mapped = w_mapped, .premap = w_premap, .edit_queued = w_edit_queued,
    .map_acquire = w_acquire, .map_release = w_release, .ctx = W, .clock_hz = 1000000000ull};
  ExecErr err = EXEC_OK;
  h->exec = h->dev.e = execMake(&dev, &h->mem, &cfg, &err);
  CHECK(h->exec && err == EXEC_OK, "execMake %d", err);
  texSetRun(h->tex, w_run, W); texSetRbEpoch(h->tex, h_on_rb_epoch, h); texSetExecuted(h->tex, w_executed, h); texSetSharedLinear(h->tex, h_on_sl_wait, h_on_sl_detach, h);
  texSetMapWake(h->tex, (void (*)(void *))execPoke, h->exec);
  for (uint32_t q = 0; q < QUEUES; q++) { W->f[q] = execFence(h->exec, &W->cell[q]); W->x[q] = execFence(h->exec, &W->xcell[q]); }
  g_xn_tm_ops = NULL;
  if (with_new) {
    CHECK((W->g = xnTmGameCreate(&h->mem, h->tex, h->exec, 64)), "no owner");
    for (uint32_t t = 0; t < NTM; t++) {
      const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
      const ExecTextureDesc x = {70, 2, 256, 256, 1, 1, 1, 1, 1};
      uint32_t st = 0;
      Tm *m = &W->tm[t];
      m->va = VA + t * 2 * MEM_PAGE; m->m = cells(t * 32, 64);
      CHECK(g_xn_tm_ops->take(W->g, &d, m->va, &x, 0, &m->id, &m->tex, &st), "the owner did not take the texture");
      add_tex(m->tex, 256, 256, m->va);
    }
  }
}
static uint64_t view_queued, view_joined, view_compared, view_differing;
static int finish(void) {
  let_all_go(); settle();
  look(0);
  for (uint32_t p = 0; p < CELLS; p += 4) cpu(p, 4, 0, 0);
  settle(); look(1);
  const int bad = V.older || V.lost || V.wrong_export || atomic_load(&W->h.dev.faults);
  if (V.wrong_export && !V.what[0]) snprintf(V.what, sizeof V.what, "an export of the old surface landed on page %u", V.watch_page);
  if (bad && !V.what[0]) snprintf(V.what, sizeof V.what, "executor faults");
  for (uint32_t t = 0; W->g && t < NTM; t++) g_xn_tm_ops->give(W->g, W->tm[t].id);
  for (uint32_t k = 0; k < SURFS; k++) if (W->s[k].on) texRemove(W->h.tex, W->s[k].id, 0);
  execDrain(W->h.exec);
  if (W->g) {
    XnTmGameStats st;
    xnTmGameStatsGet(W->g, &st);
    view_queued += st.home_queued; view_joined += st.home_joined; view_compared += st.compared; view_differing += st.differing;
  }
  xnTmGameDestroy(W->g);
  execDestroy(W->h.exec);
  texDestroy(W->h.tex);
  m_saw_jobs = NULL; m_saw_ops = NULL;
  for (Kept *k = W->kept, *n; k; k = n) { n = k->next; free(k); }
  for (Commit *c = W->commits, *n; c; c = n) { n = c->next; free(c); }
  for (uint32_t i = 0; i < V.ntex; i++) free(V.tex[i].v);
  free(W);
  return bad;
}
static int random_order(uint64_t seed, uint32_t steps) {
  begin(seed, 1);
  g_xn_home_async = getenv("TM_WRITES_MODE") ? (uint32_t)atoi(getenv("TM_WRITES_MODE")) : seed % 3;   // the old way, queued, queued and compared
  add_surface(0, 1); add_surface(1, 3);
  for (step_no = 0; step_no < steps && !V.older && !V.lost; step_no++) {
    if (!left_out(0)) step();
    if (!left_out(63) && rnd(3)) { settle(); look(0); }
  }
  const uint32_t at = step_no;
  const int wrong = finish();
  g_xn_home_async = 0;
  if (!wrong) return 0;
  printf("FAIL seed %llu, step %u: %s\n", (unsigned long long)seed, at, V.what);
  return 1;
}

static int shrink(uint64_t seed, uint32_t steps) {
  const int say = verbose;
  verbose = 0;
  fflush(stdout);
  const int keep_out = dup(1), nul = open("/dev/null", O_WRONLY);
  dup2(nul, 1);
  Sh.on = 1;
  int bad = random_order(seed, steps);
  Sh.on = 2;
  if (bad) for (int again = 1; again;) {
    again = 0;
    for (uint32_t i = POINTS; i-- > 0;) {
      if (!Sh.seen[i] || Sh.out[i] || (i % 64 && Sh.out[i / 64 * 64] && i % 64 != 63)) continue;
      Sh.out[i] = 1;
      if (random_order(seed, steps) && random_order(seed, steps)) again = 1; else Sh.out[i] = 0;
    }
  }
  fflush(stdout);
  dup2(keep_out, 1); close(keep_out); close(nul);
  verbose = 1;
  if (bad) bad = random_order(seed, steps); else printf("seed %llu does not fail\n", (unsigned long long)seed);
  verbose = say;
  return bad;
}

// fixed orders
static void view_there(void) {   // a view of the texture at page 0 is made; without the new system it is one of the old engine
  if (W->g) { g_xn_tm_ops->home(W->g, W->tm[0].id, UINT32_MAX); return; }
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc x = {70, 2, 256, 256, 1, 1, 1, 1, 1};
  const uint32_t h = execTexture(W->h.exec, &x);
  TexId id = 0;
  add_tex(h, 256, 256, VA);
  CHECK(texAdd(W->h.tex, &d, VA, h, 0, 0, &id) == TEX_OK, "today's texture");
}
static void one_list(uint32_t q, const Cmd *c, uint32_t n) {
  CmdList l = {.n = n};
  memcpy(l.c, c, n * sizeof *c);
  Blob *b = record(&l);
  for (uint32_t k = 0; k < b->nwritten; k++) if (W->s[b->written[k]].full_next) b->activate[b->nactivate++] = b->written[k], W->s[b->written[k]].full_next = 0;
  run_lists(q, &b, 1);
}
static void drawn(void) {   // surface 0 at page 1 has all its bytes newer than the memory
  add_surface(0, 1);
  one_list(0, (Cmd[]){{.kind = K_DRAW, .w = 1024, .h = SROWS}}, 1);
  settle();
  CHECK(claimed(VA + MEM_PAGE, PART), "the surface is not the newest, so the case tests nothing");
}
#define RAW(cell) {.kind = K_FILL, .va = VA + (cell) * CELL, .bytes = CELL}
#define READ(cell) {.kind = K_READ, .va = VA + (cell) * CELL, .bytes = CELL}
#define ROWS(from, n) {.kind = K_DRAW, .y = (from), .w = 1024, .h = (n)}
// A write by address over a surface's newest bytes: the surface keeps its claim, and the next one who asks gets the old pixels over them.
static void raw_then_cpu(void) { drawn(); one_list(0, (Cmd[]){RAW(17)}, 1); cpu(16, 1, 0, 0); }
static void raw_then_raw_read(void) { drawn(); one_list(0, (Cmd[]){RAW(17)}, 1); one_list(0, (Cmd[]){READ(16)}, 1); }
static void raw_then_edit(void) { drawn(); one_list(0, (Cmd[]){RAW(17)}, 1); edit(0, 1, 1, 0); }
static void raw_then_view(void) { drawn(); one_list(0, (Cmd[]){RAW(17)}, 1); settle(); view_there(); }
static void raw_whole_part(void) { drawn(); one_list(0, (Cmd[]){{.kind = K_FILL, .va = VA + 16 * CELL, .bytes = PART}}, 1); cpu(16, 1, 0, 0); }
static void raw_label(void) { drawn(); one_list(0, (Cmd[]){{.kind = K_LABEL, .va = VA + 17 * CELL, .bytes = 8}}, 1); cpu(16, 1, 0, 0); }
static void submit_two(Cmd a, Cmd c) {
  CmdList l[2] = {{.c = {a}, .n = 1}, {.c = {c}, .n = 1}};
  Blob *b[2] = {record(&l[0]), record(&l[1])};
  run_lists(0, b, 2);
}
// Write and read in one submit: the surface's bytes come out in front of the reader, so the write has to be reported by then.
static void raw_and_raw_read(void) { drawn(); submit_two((Cmd)RAW(17), (Cmd)READ(16)); }
// The surface is drawn whole behind the write, in the same list and in the next one of the submit: the draw keeps all.
static void raw_then_draw_in_list(void) { drawn(); one_list(0, (Cmd[]){RAW(17), ROWS(0, SROWS)}, 2); cpu(16, 1, 0, 0); }
static void raw_then_draw_in_submit(void) { drawn(); submit_two((Cmd)RAW(17), (Cmd)ROWS(0, SROWS)); cpu(16, 1, 0, 0); }
// The write is uploaded by the sync of the submit that draws over it. The read in the next list must not upload it again.
static void raw_then_draw_then_read(void) { drawn(); one_list(0, (Cmd[]){RAW(17)}, 1); submit_two((Cmd)ROWS(1, 1), (Cmd)READ(16)); settle(); cpu(17, 1, 0, 0); }
// A write behind a wait runs after the reader's sync and before the export for it.
static void now_it_runs(void) { W->synced = NULL; let_all_go(); settle(); }
static void raw_ran_before_export(void) { drawn(); hold(1); one_list(1, (Cmd[]){RAW(17)}, 1); W->synced = now_it_runs; one_list(0, (Cmd[]){READ(16)}, 1); }
// The same, and the reader's list then draws the surface whole: the write was told in the middle of the run, the draw takes its bytes back.
static void raw_ran_before_draw(void) { drawn(); hold(1); one_list(1, (Cmd[]){RAW(17)}, 1); W->synced = now_it_runs; one_list(0, (Cmd[]){READ(16), ROWS(0, SROWS)}, 2); cpu(16, 1, 0, 0); }
// The export in front of a raw read stands behind a fence, and somebody writes other bytes of the same 16 KiB meanwhile.
static void export_then_cpu(void) { drawn(); hold(0); one_list(0, (Cmd[]){READ(16)}, 1); cpu(17, 1, 1, 0); }
static void export_then_raw(void) { drawn(); hold(0); one_list(0, (Cmd[]){READ(16)}, 1); cpu(17, 1, 0, 0); one_list(1, (Cmd[]){RAW(17)}, 1); }
// The export for the read is in front of the whole list. When it has ended, surface and memory count as equal, though the list wrote the
// memory since; the next draw of other rows makes the surface the newest of all.
static void export_in_front(void) { drawn(); one_list(0, (Cmd[]){RAW(17), READ(16)}, 2); settle(); usleep(20000); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); }
// A draw behind a fence counts as done when it is queued; the CPU then takes other bytes of the part home.
static void draw_then_cpu(void) { drawn(); hold(0); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); cpu(17, 1, 0, 0); }
static void draw_then_view(void) { drawn(); hold(0); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); view_there(); }
static void draw_then_raw_read(void) { drawn(); hold(0); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); one_list(1, (Cmd[]){READ(17)}, 1); settle(); usleep(20000); let_all_go(); }
// A write by address behind a fence, then a draw of other rows on the same queue: the surface is filled from memory at once.
static void raw_held_then_draw(void) { drawn(); cpu(16, 4, 0, 0); hold(0); one_list(0, (Cmd[]){RAW(17)}, 1); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); }
// No draw is needed: the surface counts as equal to the memory, and the next texture made there has such a surface written back, too.
static void raw_held_then_view(void) { drawn(); cpu(16, 4, 0, 0); hold(0); one_list(0, (Cmd[]){RAW(17)}, 1); one_list(1, (Cmd[]){RAW(120)}, 1); settle(); let_all_go(); settle(); add_surface(1, 0); }
static void copy_held_then_view(void) {   // the write is a copy into a texture of the new system, or a raw one
  uint32_t x = 0, y = 0;
  while (tm_at[y * 256 + x] != 17 * 1024) if (++x == 256) x = 0, y++;
  drawn(); cpu(16, 4, 0, 0); hold(0); one_list(0, (Cmd[]){{.kind = K_COPY, .x = x, .y = y, .w = 32, .h = 32}}, 1); one_list(1, (Cmd[]){RAW(120)}, 1); settle(); let_all_go(); settle(); add_surface(1, 0);
}
// Behind the fence a draw and a raw read follow the write, all before anybody hears that the write has run. The export for the read
// takes the whole part: the surface needs the written bytes directly behind the write. In the first one the CPU stores to other bytes
// of the part between the submit's sync and its lists, so that the surface is out of date just then.
static void store_18(void) { W->synced = NULL; store_now(18); }
static void raw_held_then_read(void) {
  drawn(); cpu(16, 4, 0, 0); hold(0); W->synced = store_18;
  one_list(0, (Cmd[]){RAW(17)}, 1); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); one_list(0, (Cmd[]){READ(16)}, 1); settle(); let_all_go(); settle(); cpu(17, 1, 0, 0);
}
static void copy_held_then_read(void) {
  uint32_t a = 0;
  while (tm_at[a] != 17 * 1024) a++;
  drawn(); cpu(16, 4, 0, 0); hold(0); one_list(0, (Cmd[]){{.kind = K_COPY, .x = a % 256, .y = a / 256, .w = 1, .h = 1}}, 1); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); one_list(0, (Cmd[]){READ(16)}, 1); settle(); let_all_go(); settle(); cpu(17, 1, 0, 0);
}
// The same in one submit: the old engine hears of the write only when all lists of the submit are queued.
static void raw_and_draw(void) {
  drawn(); cpu(16, 4, 0, 0);
  CmdList l[2] = {{.c = {RAW(17)}, .n = 1}, {.c = {ROWS(0, 1)}, .n = 1}};
  Blob *b[2] = {record(&l[0]), record(&l[1])};
  run_lists(0, b, 2);
}
// A texture took the surface's bytes, then a command writes the memory, then a part of the surface is drawn again, without a barrier:
// all of the surface counts as the newest, also where it still has the pixels of before.
static void stale_draw_raw(void) { drawn(); view_there(); one_list(0, (Cmd[]){RAW(17)}, 1); one_list(0, (Cmd[]){ROWS(0, 1)}, 1); }
// The surface is given back, and its bytes are asked for later. A write by address before that, or a page edit.
static void remove_0(void) { texRemove(W->h.tex, W->s[0].id, 0); W->ghost |= W->s[0].m; W->s[0].on = 0; }
static void removed_then_raw(void) { drawn(); remove_0(); one_list(0, (Cmd[]){RAW(17)}, 1); cpu(16, 1, 0, 0); }
static void removed_then_edit(void) { drawn(); remove_0(); edit(0, 1, 1, 0); W->ghost = 0; }
// Two surfaces on common pages, drawn one after the other, each behind its aliasing barrier.
static void two_drawn(void) {
  add_surface(0, 1); add_surface(1, 3);
  one_list(0, (Cmd[]){{.kind = K_DRAW, .at = 1, .w = 1024, .h = SROWS}}, 1); settle();
  W->s[0].full_next = 1;
  one_list(0, (Cmd[]){{.kind = K_DRAW, .at = 0, .w = 1024, .h = SROWS}}, 1); settle();
}
static void alias_then_view(void) { two_drawn(); if (W->g) g_xn_tm_ops->home(W->g, W->tm[1].id, UINT32_MAX); else view_there(); }
static void alias_then_cpu(void) { two_drawn(); cpu(48, 1, 0, 0); }
// A draw behind a page edit of the surface's own memory: it is marked when it is queued, and the edit takes the mark away with the page.
static void draw_behind_edit(void) { drawn(); hold(0); edit(0, 1, 1, 0); one_list(0, (Cmd[]){ROWS(0, SROWS)}, 1); settle(); let_all_go(); }
// A write behind the edit: the edit fills the surface from the new page, the write comes after that, and the surface counts as equal.
static void raw_behind_edit(void) { drawn(); cpu(16, 4, 0, 0); hold(0); edit(0, 1, 1, 0); one_list(0, (Cmd[]){RAW(17)}, 1); settle(); let_all_go(); settle(); add_surface(1, 0); }
static void copy_behind_edit(void) {
  uint32_t x = 0, y = 0;
  while (tm_at[y * 256 + x] != 17 * 1024) if (++x == 256) x = 0, y++;
  drawn(); cpu(16, 4, 0, 0); hold(0); edit(0, 1, 1, 0); one_list(0, (Cmd[]){{.kind = K_COPY, .x = x, .y = y, .w = 32, .h = 32}}, 1); settle(); let_all_go(); settle(); add_surface(1, 0);
}
// Between the copy and its write-back another thread stores to other bytes of the part and asks for a conversion.
static void split_store(void) {
  const uint32_t c = 1; Mem *m = &W->h.mem;
  if (atomic_load(&armed[0]) & 1) atomic_fetch_and(&armed[0], ~(xnTmTouch(xnTmGameOwner(W->g), 0, 0) | 1u));
  CHECK(mock_mem_fault(m, 0, 0, MEM_W, VA + c * CELL, CELL, 0) >= 1, "touch");
  pthread_mutex_lock(&V.mu); store(VA + c * CELL, CELL, ++V.last); pthread_mutex_unlock(&V.mu);
}
static void fence_sync(void) {
  uint64_t lo = 0, hi = 0;
  xnTmGameFence(W->g, 0, &lo, &hi);
}
static void split_now(void) { split_store(); fence_sync(); }
static void split_early(void) { split_store(); xnTmGameEarly(W->g); }
static void split_one(void) {
  const uint32_t d[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
  split_store();
  g_xn_tm_ops->row(W->g, 7, 1, W->tm[0].id);
  (void)g_xn_tm_ops->name(W->g, d, 1);
  g_xn_tm_ops->sync_words(W->g, d, 1);
}
static void split_with(void (*sync)(void)) {
  uint32_t x = 0, y = 0;
  while (tm_at[y * 256 + x]) if (++x == 256) x = 0, y++;
  settle(); W->between = sync;
  one_list(0, (Cmd[]){{.kind = K_COPY, .x = x, .y = y, .w = 32, .h = 32}}, 1);
  W->between = NULL;
  XnTmGameStats st;
  xnTmGameStatsGet(W->g, &st);
  CHECK(st.copy_waits == 1, "the sync did not wait for the write-back");
}
// The surface's pixels in one row, or bytes written by address, are newer than what it knows when the CPU stores beside them.
static uint32_t gap_cell;
static void gap_now(void) { store_now(gap_cell); fence_sync(); }
static void gap_with(Cmd c, uint32_t cell, uint32_t into) {
  uint32_t a = 0;
  while (tm_at[a] != (into ? 48 * 1024 : 0)) a++;   // texture 1 behind the surface's end: texture 0 would bring the surface home first
  drawn(); settle();
  const Cmd copy = {.kind = K_COPY, .at = into, .x = a % 256, .y = a / 256, .w = 1, .h = 1};
  gap_cell = cell; W->between = gap_now;
  one_list(0, (Cmd[]){c, copy}, 2);
  W->between = NULL;
}
static void gap_beside_draw(void) { gap_with((Cmd){.kind = K_DRAW, .w = 1024, .y = 38, .h = 1}, 62, 0); }
static void gap_beside_raw(void) { gap_with((Cmd)RAW(22), 21, 1); }
static void copy_split(void) { split_with(split_now); }
static void copy_split_one(void) { split_with(split_one); }
static void copy_split_early(void) { split_with(split_early); }
// Seed 102797. The fence has been signaled but the fill has not run when the submit sync looks.
// Let it run before the copies so the second sync reports it again and converts the last part.
static void copy_after_fill(void) {
  hold(2);
  one_list(2, (Cmd[]){RAW(63)}, 1);
  execGate(W->h.exec, 1);
  let_all_go();
  W->release_fill = 1;
  W->between = fence_sync;
  uint32_t a = 0, b = 0;
  while (tm_at[a] != 60 * 1024) a++;
  while (tm_at[b] != 61 * 1024) b++;
  one_list(2, (Cmd[]){{.kind = K_COPY, .x = a % 256, .y = a / 256, .w = 1, .h = 1},
                      {.kind = K_COPY, .x = b % 256, .y = b / 256, .w = 1, .h = 1}}, 2);
  W->between = NULL;
  XnTmGameStats st;
  xnTmGameStatsGet(W->g, &st);
  CHECK(st.held_writes == 1 && st.reported_again == 1, "the held fill was not reported again");
  if (!planted) CHECK(st.sync_waits == 1 && st.copy_waits == 1 && st.copy_hits == 1, "the sync missed the copied texture");
}
// Seed 103681. The old pixels must reach physical pages 2 and 3 before the edit.
static void read_after_edit_on(uint32_t q) {
  drawn();
  const uint32_t before = atomic_load(&rows[ROW_PREMAP]);
  CHECK(claimed(VA + 3 * MEM_PAGE, PART), "no claim on the page to replace");
  hold(1);
  edit(1, 2, 2, 0);
  if (q != 1) {
    execSignal(W->h.exec, 1, W->x[1], 1);
    execWait(W->h.exec, q, W->x[1], 1);
  }
  pthread_mutex_lock(&V.mu);
  V.watch_page = W->slot[3];
  V.check_reads = 1;
  pthread_mutex_unlock(&V.mu);
  one_list(q, (Cmd[]){READ(48)}, 1);
  let_all_go();
  settle();
  CHECK(atomic_load(&rows[ROW_PREMAP]) > before, "no export before the edit");
  for (uint32_t p = 2; p <= 3; p++)
    CHECK(!memcmp(W->h.mem.page_data[p], V.truth[p], MEM_PAGE), "premap missed old page %u", p);
  if (!planted) {
    CHECK(W->left_out == 1 && !W->raw_jobs && !W->raw_parts, "the export or snapshot kept an edited page");
    CHECK(V.reads == 1 && !V.stale_reads, "the read missed the replacement bytes");
  }
  ExecEditRange *edits;
  CHECK(!execPendingEdits(W->h.exec, 1, &edits), "a finished edit is still pending");
}
static void read_after_edit(void) { read_after_edit_on(1); }
static void read_after_fence(void) { read_after_edit_on(2); }
static void read_before_edit(void) {
  V.check_reads = 1;
  drawn();
  hold(1);
  one_list(1, (Cmd[]){READ(48)}, 1);
  edit(1, 2, 2, 0);
  CHECK(!W->left_out && W->raw_jobs && W->raw_parts, "the earlier read lost its export");
  let_all_go();
  settle();
  CHECK(V.reads == 1 && !V.stale_reads, "the earlier read missed the surface bytes");
}
static void read_across_edit(void) {
  V.check_reads = 1;
  drawn();
  hold(1);
  W->check_mapping = 1;
  W->gone[W->ngone++] = W->slot[2];
  W->slot[2] = W->spare[--W->nspare];
  map_slots(1, 1, 3);   // replace only the middle page
  one_list(1, (Cmd[]){{.kind = K_READ, .va = VA + 2 * MEM_PAGE - CELL, .bytes = MEM_PAGE + 2 * CELL}}, 1);
  CHECK(W->left_out == 1 && W->raw_jobs >= 2 && W->raw_parts == 2, "the two ends need exports and snapshots");
  let_all_go();
  settle();
  CHECK(!W->check_mapping && V.reads == 1 && !V.stale_reads, "the read missed bytes on one side of the edit");
}
static void edit_fence_limits(void) {
  Exec *e = W->h.exec;
  ExecEditRange *v;
  hold(1);
  edit(1, 2, 1, 0);
  execSignal(e, 1, W->x[1], 1);
  edit(1, 3, 1, 0);
  CHECK(!execPendingEdits(e, 2, &v), "an unordered queue lost its export");
  execWait(e, 2, W->x[1], 1);
  execSignal(e, 2, W->x[2], 1);
  execWait(e, 0, W->x[2], 1);
  CHECK(execPendingEdits(e, 0, &v) == 1 && v[0].lo == VA + 2 * MEM_PAGE && v[0].hi == VA + 3 * MEM_PAGE,
        "only the edit before the signal should pass through the two waits");
  free(v);
  let_all_go();
}
static const struct { const char *name; void (*run)(void); uint32_t fault; int today; } cases[] = {
  {"raw_then_cpu", raw_then_cpu, 0, 1}, {"raw_then_raw_read", raw_then_raw_read, 0, 1}, {"raw_then_edit", raw_then_edit, 0, 1},
  {"raw_then_view", raw_then_view, 0, 1}, {"raw_whole_part", raw_whole_part, 0, 1}, {"raw_label", raw_label, 0, 1},
  {"raw_and_raw_read", raw_and_raw_read, 0, 0}, {"raw_then_draw_in_list", raw_then_draw_in_list, 0, 0}, {"raw_then_draw_in_submit", raw_then_draw_in_submit, 0, 0}, {"raw_ran_before_export", raw_ran_before_export, 0, 0}, {"raw_ran_before_draw", raw_ran_before_draw, 0, 0},
  {"export_then_cpu", export_then_cpu, HELD_EXPORT, 1}, {"export_then_raw", export_then_raw, HELD_EXPORT, 1}, {"export_in_front", export_in_front, 0, 1},
  {"draw_then_cpu", draw_then_cpu, HELD_DRAW, 1}, {"draw_then_view", draw_then_view, HELD_DRAW, 1}, {"draw_then_raw_read", draw_then_raw_read, HELD_DRAW, 1}, {"raw_held_then_draw", raw_held_then_draw, 0, 1},
  {"raw_held_then_view", raw_held_then_view, 0, 1}, {"copy_held_then_view", copy_held_then_view, 0, 0}, {"raw_then_draw_then_read", raw_then_draw_then_read, 0, 1}, {"raw_held_then_read", raw_held_then_read, 0, 1}, {"copy_held_then_read", copy_held_then_read, 0, 0}, {"raw_and_draw", raw_and_draw, 0, 1}, {"stale_draw_raw", stale_draw_raw, STALE_DRAW, 1},
  {"removed_then_raw", removed_then_raw, 0, 1}, {"removed_then_edit", removed_then_edit, REMOVED_THEN_EDIT, 1},
  {"draw_behind_edit", draw_behind_edit, WRITE_BEHIND_EDIT, 1}, {"raw_behind_edit", raw_behind_edit, 0, 1}, {"copy_behind_edit", copy_behind_edit, 0, 0}, {"alias_then_view", alias_then_view, 0, 1}, {"alias_then_cpu", alias_then_cpu, 0, 1},
  {"copy_split", copy_split, 0, 0}, {"copy_after_fill", copy_after_fill, 0, 0},
  {"gap_beside_draw", gap_beside_draw, STORE_IN_GAP, 0}, {"gap_beside_raw", gap_beside_raw, STORE_IN_GAP, 0},
  {"copy_split_one", copy_split_one, 0, 0}, {"copy_split_early", copy_split_early, 0, 0},
  {"read_after_edit", read_after_edit, 0, 1}, {"read_after_fence", read_after_fence, 0, 1},
  {"read_before_edit", read_before_edit, 0, 1}, {"read_across_edit", read_across_edit, 0, 1},
  {"edit_fence_limits", edit_fence_limits, 0, 1},
};
static int halfway_loads;
void xn_tm_halfway(void) { if (halfway_loads) xnTmGameLoaded(W->g, VA, PART); }
static uint64_t all_jobs;
static uint64_t slow_jobs(void) {
  XnTmGameStats a, b;
  uint64_t lo = 0, hi = 0;
  const uint32_t d[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
  xnTmGameStatsGet(W->g, &a);
  g_xn_tm_ops->row(W->g, 7, 1, W->tm[0].id);
  (void)g_xn_tm_ops->name(W->g, d, 1);
  xnTmGameFence(W->g, 0, &lo, &hi);
  xnTmGameStatsGet(W->g, &b);
  all_jobs = b.jobs - a.jobs;
  return b.conservative - a.conservative;
}
static int loaded_kinds(void) {
  int bad = 0;
#define WANT(slow, what) do { const uint64_t n = slow_jobs(); if (!!n != (slow) || !all_jobs) { printf("FAIL loaded: %s: %llu slow jobs of %llu\n", what, (unsigned long long)n, (unsigned long long)all_jobs); bad++; } } while (0)
  {
    begin(1, 1);
    cpu(0, 4, 1, 0); WANT(0, "a page the GPU never wrote");
    one_list(0, (Cmd[]){RAW(1)}, 1); settle(); WANT(1, "the GPU wrote it");
    cpu(0, 4, 1, 0); WANT(0, "loaded over an old write of the GPU");
    one_list(0, (Cmd[]){RAW(1)}, 1); settle(); WANT(1, "the GPU wrote it again");
    cpu(0, 2, 1, 0); WANT(1, "only half of the part was loaded");
    hold(0); one_list(0, (Cmd[]){RAW(1)}, 1);
    xnTmGameLoaded(W->g, VA, PART); let_all_go(); settle(); WANT(1, "loaded before the write of the GPU had run");
    one_list(0, (Cmd[]){RAW(1)}, 1); settle();
    halfway_loads = 1; WANT(1, "loaded by another thread between the two kinds"); halfway_loads = 0;
    drawn(); cpu(16, 48, 1, 0); WANT(1, "a surface was there");   // everything the conversion covers
    settle(); bad += finish();
  }
  printf("%s loaded_kinds\n", bad ? "FAIL  " : "right ");
  return bad;
}
static const Named faults[] = {{"held_export", HELD_EXPORT}, {"held_draw", HELD_DRAW}, {"store_in_gap", STORE_IN_GAP}, {"stale_draw", STALE_DRAW}, {"removed_then_edit", REMOVED_THEN_EDIT}, {"write_behind_edit", WRITE_BEHIND_EDIT}};
static int fixed(uint32_t i, int with_new) { if (verbose) printf("%s, %s\n", cases[i].name, with_new ? "new system" : "today's"); begin(1, with_new); cases[i].run(); settle(); return finish(); }
static int planted_faults(void) {
  int bad = 0;
  for (int fault = NO_COPY_LOCK; fault <= IGNORE_EDITS; fault++) {
    planted = fault;
    begin(1, 1);
    if (fault == NO_COPY_LOCK) copy_after_fill(); else read_after_edit();
    const int failed = finish();
    const int caught = failed && (fault == NO_COPY_LOCK ? V.lost : V.wrong_export);
    printf("%s planted %s: %s\n", caught ? "caught" : "FAIL  ", fault == NO_COPY_LOCK ? "missing copy lock" : "ignored edit", V.what);
    bad += !caught;
  }
  planted = NO_FAULT;
  return bad;
}

static void on_alarm(int s) { (void)s; static const char m[] = "FAIL test_tm_writes: stuck, ended by its own watchdog\n"; (void)!write(1, m, sizeof m - 1); _exit(3); }
static void at_place(void *ctx, uint32_t x, uint32_t y, uint64_t at) { tm_at[y * 256 + x] = (uint32_t)((((const GpuConvertJob *)ctx)->va - VA + at) / 4); }
int main(int argc, char **argv) {
  signal(SIGALRM, on_alarm);
  alarm(1500);
  setvbuf(stdout, NULL, _IOLBF, 0);
  verbose = getenv("TM_WRITES_SAY") != NULL;   // of this test program only
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  char why[96];
  XnTmTex *t = xnTmTexMake(&d, why);
  CHECK(t, "%s", why);
  static GpuConvertJob jobs[1024];
  const uint32_t nj = xnTmTexBackJobs(t, VA, 1, VA, VA + 4 * MEM_PAGE, jobs, 1024);
  CHECK(nj && nj <= 1024, "jobs");
  for (uint32_t i = 0; i < nj; i++) elements(&jobs[i], at_place, &jobs[i]);
  static uint8_t seen[256 * 256];
  for (uint32_t i = 0; i < 256 * 256; i++) { CHECK(tm_at[i] < 256 * 256 && !seen[tm_at[i]], "the layout"); seen[tm_at[i]] = 1; }
  xnTmTexFree(t);
  if (argc == 3 && !strcmp(argv[1], "--case")) {
    for (uint32_t i = 0; i < sizeof cases / sizeof *cases; i++) if (!strcmp(argv[2], cases[i].name)) { const int bad = fixed(i, !getenv("TM_WRITES_OLD")); printf("%s: %s\n", argv[2], bad ? V.what : "no fault"); return bad; }
    return 2;
  }
  if (argc == 3 && !strcmp(argv[1], "--shrink")) return shrink(strtoull(argv[2], NULL, 0), 40);
  if (argc == 2 && !strcmp(argv[1], "--planted")) return planted_faults() != 0;
  uint64_t first = 1, n = 400; uint32_t steps = 40; int bad = 0;
  if (argc > 2 && !strcmp(argv[1], "--open")) {
    for (uint32_t i = 0; i < sizeof faults / sizeof *faults; i++) if (!strcmp(argv[2], faults[i].name) || !strcmp(argv[2], "all")) allow |= faults[i].v;
    CHECK(allow, "no such fault");
    argc -= 2; argv += 2;
  }
  if (argc > 1) first = strtoull(argv[1], NULL, 0);
  if (argc > 2) n = strtoull(argv[2], NULL, 0);
  for (uint64_t s = first; s < first + n; s++) if (random_order(s, steps)) { bad++; if (allow) return 1; if (bad == 10) break; }
  printf("test_tm_writes: %llu random orders of %u steps, %d failed; reached:", (unsigned long long)n, steps, bad);
  for (uint32_t i = 0; i < ROWS_N; i++) printf("%s %s %u", i ? "," : "", row_name[i], atomic_load(&rows[i]));
  printf("\nexports queued for views %llu, joined %llu, parts compared with the old way %llu, differing %llu\n", (unsigned long long)view_queued, (unsigned long long)view_joined,
         (unsigned long long)view_compared, (unsigned long long)view_differing);
  if (view_differing) { printf("FAIL: a queued export left other bytes than the old way\n"); bad++; }
  if (n > 2 && !getenv("TM_WRITES_MODE") && (!view_queued || !view_compared)) { printf("FAIL: no view has queued its export\n"); bad++; }
  if (allow) return 0;
  if (n > 1) for (uint32_t i = 0; i < ROWS_N; i++) if (!atomic_load(&rows[i])) { printf("FAIL: never reached: %s\n", row_name[i]); bad++; }
  if (argc > 1) return bad != 0;
  // The open faults, each in the smallest order that shows it. When one is mended, its case fails here: then take it off the list, so
  // that the random orders run into it from there on.
  bad += loaded_kinds();
  bad += planted_faults();
  uint32_t mended = 0, right = 0;
  for (uint32_t i = 0; i < sizeof cases / sizeof *cases; i++) {
    const int now = fixed(i, 1);
    char what[sizeof V.what]; memcpy(what, V.what, sizeof what);
    const int old = cases[i].today ? fixed(i, 0) : 0;
    if (!cases[i].fault) {   // has to be right
      printf("%s %-20s %s\n", now || old ? "FAIL  " : "right ", cases[i].name, now ? what : old ? V.what : "");
      bad += now || old; right++;
      continue;
    }
    printf("%s %-20s new system: %s; today's: %s\n", now ? "open  " : "MENDED", cases[i].name, now ? what : "no fault", !cases[i].today ? "not tried (the place is new)" : old ? V.what : "no fault");
    mended += !now;
  }
  if (mended) printf("FAIL: %u open faults do not show any more\n", mended);
  printf("test_tm_writes: %d failed, %zu cases of open faults\n", bad, sizeof cases / sizeof *cases - mended - right);
  return bad || mended;
}
