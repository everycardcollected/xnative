// CPU test, on the real executor, the real old engine (tex_store.c, coherence.rs) and the real owner of the new texture memory: every
// place where src/gfx/xn_tm_game.c waits for a surface's bytes gets them, whatever else is queued, and takes the surface's claim.
// Guest memory and the device are the stand-ins of test_map_busy_deadlock.c, so nothing here touches the GPU.
//
//   places   made (take), command (hold), view (home: CreateShaderResourceView and the bridge), descriptor (sync_words: CopyDescriptors)
//   while    idle        nothing else is queued
//            fence       the draw's own queue stands behind a fence that is signaled only after the wait
//            batch       the waiting thread has a batch open and has queued a list in it
//            other_batch another thread has a batch open, and closes it only after the wait
//   cut list              the wait between two pieces of one list, and what the second one reads; see there
//   test_tm_home          every place must come back under every condition
//   test_tm_home --neg    an early conversion, an overwritten store and an early unmap must each change the bytes
//   test_tm_home_neg --neg    also removes the executor's wake inside an open batch
// It ends by itself: a wait that is not back after LIMIT_MS is reported and the program exits 1.
#define main map_busy_main
#include "test_map_busy_deadlock.c"
#undef main
#include <signal.h>
#include "exec_upload.h"
#include "gfx_internal.h"
#include "xn_tm_again.h"
#include "xn_tm_cost.h"
#include "xn_tm_free.h"
#include "xn_tm_game.h"
#include "xn_prof.h"
#include "xn_tm_guard.h"
void execLeftBoundAdd(Exec *e, const ExecConvert *j, uint64_t va, uint64_t bytes) { (void)e; (void)j; (void)va; (void)bytes; }   // in exec_metal.m

enum { LIMIT_MS = 5000, NEG_MS = 1500, ASLEEP_MS = 50, NPAGES = 4 };   // ASLEEP_MS: exec sleeps before the batch opens (one that has taken a list of it looks again by itself)
enum { P_MADE, P_COMMAND, P_VIEW, P_DESCRIPTOR, P_N };
enum { W_IDLE, W_FENCE, W_BATCH, W_OTHER_BATCH, W_N };
static const char *const place_name[P_N] = {"made", "command", "view", "descriptor"}, *const while_name[W_N] = {"idle", "fence", "batch", "other_batch"};
static const uint64_t VA = MOCK_VA_BASE;

// stand-ins that neither the harness nor the linked sources have
uint32_t xnTmGuardPageAt(Mem *m, uint64_t va) { return memGpuPageAt(m, va); }
void xnTmGuardProtect(Mem *m, const XnTmArm *a, uint32_t n) { (void)m; (void)a; (void)n; }
void xnTmGuardOn(Mem *m, XnTm *t) { (void)m; (void)t; }
void xnTmGuardOff(Mem *m) { (void)m; }
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) {
  const ExecObject o = {.kind = EXEC_TEXTURE, .format = d->format, .type = d->type, .width = d->width, .height = d->height, .depth = 1, .levels = d->levels, .slices = 1, .samples = 1, .usage = d->usage};
  const ExecHandle h = execAdd(e, &o);
  if (h) execObject(h)->self_handle = h;
  return h;
}
// How a case makes the visitor impossible: no handle for it; and besides, the game may not read the page.
enum { H_VISITOR, H_REFUSED, H_UNREADABLE, H_N };
static const char *const how_name[H_N] = {"", ", visitor refused", ", visitor refused and page not readable"};
static _Atomic int how_home;
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return how_home ? 0 : execTexture(e, d); }
void *memHostBegin(Mem *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) {   // the real old engine is asked, as mem.m asks it
  (void)bad;
  if (how_home == H_UNREADABLE) return NULL;
  for (uint64_t p = va & ~0x3fffull; p < va + n; p += 0x4000)
    if (!mock_mem_fault(m, memGpuPageAt(m, p), p >> 14 & 3, access, p > va ? p : va, 1, 0)) return NULL;
  return m->page_data;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t n) { (void)m; (void)va; (void)n; }
// Shared heaps: this device has none.
int execPlacesStart(Exec *e) { (void)e; return 0; }
void execTexturePlace(ExecHandle h) { (void)h; }
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { (void)e; (void)d; return 0; }
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx);
void execTextureId(ExecHandle h, uint32_t id);
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx) { (void)e; (void)fn; (void)ctx; }
void execTextureId(ExecHandle h, uint32_t id) { (void)h; (void)id; }
uint32_t g_xn_levels_check;
void execTextureTellPlace(Exec *e, ExecHandle h);
void execTextureTellPlace(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; (void)first; (void)raise; }
void execPlacesLook(Exec *e) { (void)e; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }
const XnTmOps *g_xn_tm_ops;   // xnTmGameCreate sets it
void gfxLock(GfxDevice *d) { (void)d; }
void gfxUnlock(GfxDevice *d) { (void)d; }
XnTmFree *xnTmFreeStartGame(struct GfxDevice *d, XnTm *t, void (*r)(void *, const XnTmFreeDesc *, uint32_t, uint32_t *, uint32_t *), void (*a)(void *), void (*w)(void *, uint64_t, const uint32_t *), void *c) { (void)d; (void)t; (void)r; (void)a; (void)w; (void)c; return NULL; }
void xnTmFreePresent(XnTmFree *f) { (void)f; }
void xnTmFreeQuit(XnTmFree *f) { (void)f; }
void xnTmFreeStop(XnTmFree *f) { (void)f; }
void xnTmFreeStatsGet(XnTmFree *f, XnTmFreeStats *s) { (void)f; (void)s; }
void xnTmFreeReport(XnTmFree *f, const char *w) { (void)f; (void)w; }

// the wait, on a thread of its own
static _Atomic uint32_t back_jobs;    // conversions surface -> memory that somebody waited for
static _Atomic uint32_t back_on[NPAGES];   // the same by guest page from VA; both ways, so a merge of CPU bytes counts too
static uint64_t run_and_count(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (jobs[i].to_title) atomic_fetch_add(&back_jobs, 1);
    for (uint64_t p = 0; p < NPAGES; p++) if (jobs[i].va < VA + (p + 1) * MEM_PAGE && jobs[i].va + jobs[i].bytes > VA + p * MEM_PAGE) atomic_fetch_add(&back_on[p], 1);
  }
  return execConvertSync(((Harness *)ctx)->exec, jobs, n);
}
typedef struct { XnTmGame *g; Harness *h; int place, in_batch; uint32_t id, tex; _Atomic int done; } Waiter;
static void make(XnTmGame *g, uint32_t *id, uint32_t *tex) {
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {70, 2, 256, 256, 1, 1, 1, 1, 1};
  uint32_t st = 0;
  CHECK(g_xn_tm_ops->take(g, &d, VA, &t, 0, id, tex, &st), "the owner did not take the texture");
}
typedef struct { ExecStream s; ExecOp op; ExecCopy c; } List;
static void list_done(ExecStream *s, void *ctx) { (void)s; free(ctx); }
static void a_list(Exec *e, uint32_t q) {   // something for queue q; the executor keeps the stream until it is done
  List *l = calloc(1, sizeof *l);
  CHECK(l, "memory");
  l->op = (ExecOp){EXEC_OP_COPY, 0};
  l->c = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = VA + 20 * MEM_PAGE, .to_va = VA + 21 * MEM_PAGE, .bytes = 64};
  l->s = (ExecStream){.version = EXEC_VERSION, .ops = &l->op, .nops = 1, .copies = &l->c, .ncopies = 1, .done = list_done, .ctx = l};
  CHECK(execSubmit(e, q, &l->s) != 0, "execSubmit");
}
static void *waiter(void *x) {
  Waiter *w = x;
  const XnTmOps *o = g_xn_tm_ops;
  if (w->in_batch) { sleep_ms(ASLEEP_MS); execBatchBegin(w->h->exec); a_list(w->h->exec, 0); }
  switch (w->place) {
  case P_MADE: make(w->g, &w->id, &w->tex); break;
  case P_COMMAND: o->hold(w->g, &w->id, 1); break;
  case P_VIEW: o->home(w->g, w->id, 0xffffu); break;
  default: {
    const uint32_t d[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
    o->row(w->g, 7, 1, w->id);
    (void)o->name(w->g, d, 1);
    o->sync_words(w->g, d, 1);
  } }
  if (w->in_batch) execBatchEnd(w->h->exec);
  if (w->place == P_COMMAND) o->let_go(w->g, &w->id, 1);
  atomic_store_explicit(&w->done, 1, memory_order_release);
  return NULL;
}
static int one(int place, int cond, int how, int neg) {
  // On the heap: with --neg the stuck threads stay behind and go on using them.
  Harness *hp = calloc(1, sizeof *hp);
  Waiter *wp = calloc(1, sizeof *wp);
  CHECK(hp && wp, "memory");
  harness_init(hp, 0);
  texSetRun(hp->tex, run_and_count, hp);
  XnTmGame *g = xnTmGameCreate(&hp->mem, hp->tex, hp->exec, 64);
  CHECK(g, "no owner");
  const XnTmOps *o = g_xn_tm_ops;
  *wp = (Waiter){.g = g, .h = hp, .place = place, .in_batch = cond == W_BATCH};
  if (place != P_MADE) {
    make(g, &wp->id, &wp->tex);
    if (place != P_DESCRIPTOR) { o->hold(g, &wp->id, 1); o->sync(g); o->let_go(g, &wp->id, 1); }   // for a descriptor the rest stays out of date
  }
  // The surface: linear, on the first three of the texture's four pages, and drawn.
  const TexDesc sd = make_linear_desc(1024, 48);
  const ExecTextureDesc st = {80, 2, 1024, 48, 1, 1, 1, 1, 7};
  TexId s = 0;
  CHECK(texAdd(hp->tex, &sd, VA, execTexture(hp->exec, &st), 0, 1, &s) == TEX_OK, "the surface");
  o->surface(g, s, VA, 1024 * 4 * 48);
  sync_tex(hp);
  static uint64_t cell;
  cell = 0;
  ExecFence *f = execFence(hp->exec, &cell);
  if (cond == W_FENCE) execWait(hp->exec, 0, f, 1);
  a_list(hp->exec, 0);
  texGpuWroteArea(hp->tex, s, NULL, 1, 0);
  o->surface_wrote(g, EXEC_MAINT_QUEUE, s, 0);
  CHECK(texExportGpuRawRange(hp->tex, VA, NPAGES * MEM_PAGE, NULL, 0) != 0, "the surface is not the newest, so the case tests nothing");
  if (cond == W_OTHER_BATCH) { sleep_ms(ASLEEP_MS); execBatchBegin(hp->exec); a_list(hp->exec, 1); }
  atomic_store(&back_jobs, 0);
  how_home = how;
  pthread_t t;
  CHECK(pthread_create(&t, NULL, waiter, wp) == 0, "pthread_create");
  const uint64_t t0 = now_ns();
  while (!atomic_load_explicit(&wp->done, memory_order_acquire) && now_ns() - t0 < (neg ? NEG_MS : LIMIT_MS) * 1000000ull) sleep_ms(1);
  const int hung = !atomic_load_explicit(&wp->done, memory_order_acquire);
  how_home = 0;
  if (neg) return hung;   // nothing can be taken down here; the program ends with _exit
  if (hung) { printf("FAIL test_tm_home: %s while %s: still waiting after %d ms\n", place_name[place], while_name[cond], LIMIT_MS); fflush(stdout); _exit(1); }
  pthread_join(t, NULL);
  int bad = 0;
#define WANT(x, ...) do { if (!(x)) { printf("FAIL test_tm_home: %s while %s%s: ", place_name[place], while_name[cond], how_name[how]); printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)
  WANT((how == H_UNREADABLE) == !atomic_load(&back_jobs), "%u conversions home", atomic_load(&back_jobs));
  WANT(!texExportGpuRawRange(hp->tex, VA, NPAGES * MEM_PAGE, NULL, 0), "the surface still counts as the newest");
  if (cond == W_OTHER_BATCH) execBatchEnd(hp->exec);
  if (cond == W_FENCE) execFenceSet(f, 1);
  execDrain(hp->exec);
  // Its claim is gone, not only its bytes written: whatever comes to this memory next, the surface is never written back over it.
  atomic_store(&back_jobs, 0);
  const TexDesc nd = make_linear_desc(512, 96);
  TexId next = 0;
  CHECK(texAdd(hp->tex, &nd, VA, execTexture(hp->exec, &st), 0, 0, &next) == TEX_OK, "the next texture");
  WANT(!atomic_load(&back_jobs), "the surface's old bytes were written back a second time (%u conversions)", atomic_load(&back_jobs));
  texRemove(hp->tex, next, 0);
  XnTmGameStats gs;
  xnTmGameStatsGet(g, &gs);
  WANT(gs.homes == 1 && gs.homed == (how ? 0 : 12) && gs.home_refused == (how != 0) && !gs.claims_kept && gs.home_ns >= gs.home_max_ns && gs.home_max_ns, "counted %llu waits, %llu parts, %llu refused", (unsigned long long)gs.homes, (unsigned long long)gs.homed, (unsigned long long)gs.home_refused);
  static uint64_t asked;   // one draw in 256 is asked about; the first is one of them
  asked += gs.newer_asked;
  WANT(asked && gs.newer_yes == gs.newer_asked, "the old store knew %llu of %llu draws", (unsigned long long)gs.newer_yes, (unsigned long long)gs.newer_asked);
  WANT(!atomic_load(&hp->dev.faults), "%u executor faults", atomic_load(&hp->dev.faults));
  o->give(g, wp->id);
  texRemove(hp->tex, s, 0);
  execDrain(hp->exec);
  xnTmGameDestroy(g);
  harness_destroy(hp);
  free(hp); free(wp);
  return bad;
}
// a list cut in two: execute() (gfx_queue.c) marks what the first piece drew, brings it home and only then queues the second
// The list draws the surface, copies into the first of the texture's four pages, and reads the whole texture. The device here works on
// real bytes, in the order in which it is given the work, so the second piece reads what the first one wrote or the test fails.
//   idle      nothing else is queued        fence   the list's own queue stands behind a fence that is signaled only after the list
//   submitter another thread goes on submitting to another queue
// Always inside the open batch of the list, as in execute().
enum { C_IDLE, C_FENCE, C_SUBMITTER, C_N };
enum { BEFORE = 0x10, DRAWN = 0x20, COPIED = 0x30, DRAWN_AT = 20, COPIED_AT = 24, READ_AT = 32, SPAN = NPAGES * MEM_PAGE };
static const char *const cut_name[C_N] = {"idle", "fence", "submitter"};
static struct { uint32_t handle; uint8_t at[SPAN]; } held[8];   // what the textures hold, by guest offset from VA; exec's thread
static uint8_t *bytes_of(uint32_t handle) {
  for (uint32_t i = 0; i < 8; i++) if (held[i].handle == handle || !held[i].handle) { held[i].handle = handle; return held[i].at; }
  CHECK(0, "too many textures"); return NULL;
}
static void saw_jobs(Mem *m, const ExecConvert *j, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    CHECK(j[i].va >= VA && j[i].va + j[i].bytes <= VA + SPAN, "a conversion outside the texture");
    uint8_t *g = (uint8_t *)m->page_data + (j[i].va - VA), *t = bytes_of(j[i].texture) + (j[i].va - VA);
    if (j[i].to_title) memcpy(g, t, j[i].bytes); else memcpy(t, g, j[i].bytes);
  }
}
static void saw_ops(Mem *m, const ExecStream *s, uint32_t from, uint32_t to) {
  for (uint32_t i = from; i < to; i++) {
    if (s->ops[i].op != EXEC_OP_COPY) continue;
    const ExecCopy *c = &s->copies[s->ops[i].at];
    if (c->kind == EXEC_COPY_TO_TEXTURE) memcpy(bytes_of(c->to_texture), (uint8_t *)m->page_data + (c->from_va - VA), c->bytes);
    if (c->kind == EXEC_COPY_FROM_TEXTURE) memcpy((uint8_t *)m->page_data + (c->to_va - VA), bytes_of(c->from_texture), c->bytes);
  }
}
typedef struct { ExecStream s; ExecOp op[3]; ExecCopy c[3]; } Drawing;
static ExecStream *drawing(uint32_t surface, uint32_t texture, uint32_t from, uint32_t to) {   // its ops [from, to)
  Drawing *l = calloc(1, sizeof *l);
  CHECK(l, "memory");
  for (uint32_t i = 0; i < 3; i++) l->op[i] = (ExecOp){EXEC_OP_COPY, i};
  l->c[0] = (ExecCopy){.kind = EXEC_COPY_TO_TEXTURE, .to_texture = surface, .from_va = VA + DRAWN_AT * MEM_PAGE, .bytes = 3 * MEM_PAGE, .row_bytes = 4096, .size = {1024, 48, 1}};
  l->c[1] = (ExecCopy){.kind = EXEC_COPY_TO_TEXTURE, .to_texture = texture, .from_va = VA + COPIED_AT * MEM_PAGE, .bytes = MEM_PAGE, .row_bytes = 512, .size = {128, 128, 1}};
  l->c[2] = (ExecCopy){.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = texture, .to_va = VA + READ_AT * MEM_PAGE, .bytes = SPAN, .row_bytes = 1024, .size = {256, 256, 1}};
  l->s = (ExecStream){.version = EXEC_VERSION, .ops = l->op + from, .nops = to - from, .copies = l->c, .ncopies = 3, .done = list_done, .ctx = l};
  return &l->s;
}
typedef struct { XnTmGame *g; Harness *h; uint32_t id, tex, stex; TexId s; int cond, how, no_home; _Atomic int open, done; } Cut;
static void *cutter(void *x) {   // the calls of execute(), in its order
  Cut *w = x;
  const XnTmOps *o = g_xn_tm_ops;
  Exec *e = w->h->exec;
  o->hold(w->g, &w->id, 1);
  o->sync(w->g);
  sleep_ms(ASLEEP_MS);
  execBatchBegin(e);
  ExecStream *first = drawing(w->stex, w->tex, 0, 1), *second = drawing(w->stex, w->tex, 1, 3), *whole = drawing(w->stex, w->tex, 0, 3);
  CHECK(o->over(w->g, w->s, w->id), "the texture does not lie over the surface, so nothing would be cut");
  CHECK(execSubmit(e, 0, first) != 0, "execSubmit");
  atomic_store(&w->open, 1);
  if (w->cond == C_SUBMITTER) sleep_ms(5);
  const uint64_t at = execArrivalEpoch(e);
  texGpuWroteArea(w->h->tex, w->s, NULL, 1, at);
  o->surface_wrote(w->g, EXEC_MAINT_QUEUE, w->s, at);
  if (!w->no_home) { how_home = w->how; o->home(w->g, w->id, UINT32_MAX); how_home = 0; o->sync(w->g); }
  CHECK(o->copied_next(w->g, &w->id, 1, second, 0, 2) == 2, "cut although only a read elsewhere follows");
  o->copied_begin(w->g);
  CHECK(execSubmit(e, 0, second) != 0, "execSubmit");
  o->copied_into(w->g, 0, &w->id, 1, whole, 1, 3);
  o->copied(w->g, 0, &w->id, 1, whole, execArrivalEpoch(e));
  execBatchEnd(e);
  o->let_go(w->g, &w->id, 1);
  free(whole->ctx);
  atomic_store_explicit(&w->done, 1, memory_order_release);
  return NULL;
}
static void *submitter(void *x) {
  Cut *w = x;
  while (!atomic_load(&w->open)) sleep_ms(1);
  for (int i = 0; i < 3000 && !atomic_load(&w->done); i++) { a_list(w->h->exec, 1); sleep_ms(1); }
  return NULL;
}
static void fill(Harness *h, uint32_t page, uint32_t n, int v) { memset((uint8_t *)h->mem.page_data + page * MEM_PAGE, v, n * MEM_PAGE); }
static void look(Harness *h, uint32_t page, uint8_t out[NPAGES]) {   // one value a page; 0xff = not one value
  for (uint32_t p = 0; p < NPAGES; p++) {
    const uint8_t *b = h->mem.page_data[page + p];
    out[p] = b[0];
    for (uint32_t i = 1; i < MEM_PAGE; i++) if (b[i] != b[0]) { out[p] = 0xff; break; }
  }
}
typedef struct { uint8_t read[NPAGES], mem[NPAGES]; } Seen;   // what the list read from the texture; guest memory when somebody asks for it later
static void surface(Harness *h, uint32_t *handle, TexId *id) {
  const TexDesc sd = make_linear_desc(1024, 48);
  const ExecTextureDesc st = {80, 2, 1024, 48, 1, 1, 1, 1, 7};
  *handle = execTexture(h->exec, &st);
  CHECK(texAdd(h->tex, &sd, VA, *handle, 0, 1, id) == TEX_OK, "the surface");
}
static void ask(Harness *h, Seen *out) {
  const TexDesc nd = make_linear_desc(1024, 64);
  const ExecTextureDesc st = {80, 2, 1024, 64, 1, 1, 1, 1, 7};
  TexId next = 0;
  execDrain(h->exec);
  look(h, READ_AT, out->read);
  CHECK(texAdd(h->tex, &nd, VA, execTexture(h->exec, &st), 0, 0, &next) == TEX_OK, "the next texture");
  execDrain(h->exec);
  look(h, 0, out->mem);
  texRemove(h->tex, next, 0);
}
static void scene(Harness *h) {
  memset(held, 0, sizeof held);
  m_saw_jobs = saw_jobs; m_saw_ops = saw_ops;
  fill(h, 0, NPAGES, BEFORE); fill(h, DRAWN_AT, 3, DRAWN); fill(h, COPIED_AT, 1, COPIED);
}
static Seen as_today(int cond) {   // the same list, uncut, with both textures in the old engine
  Harness *h = calloc(1, sizeof *h);
  CHECK(h, "memory");
  harness_init(h, 0);
  scene(h);
  uint32_t stex = 0, ttex; TexId s = 0, t = 0;
  surface(h, &stex, &s);
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc td = {70, 2, 256, 256, 1, 1, 1, 1, 1};
  ttex = execTexture(h->exec, &td);
  CHECK(texAdd(h->tex, &d, VA, ttex, 0, 0, &t) == TEX_OK, "today's texture");
  sync_tex(h);
  static uint64_t cell; cell = 0;
  ExecFence *f = execFence(h->exec, &cell);
  if (cond == C_FENCE) execWait(h->exec, 0, f, 1);
  CHECK(execSubmit(h->exec, 0, drawing(stex, ttex, 0, 3)) != 0, "execSubmit");
  const uint64_t at = execArrivalEpoch(h->exec);
  texGpuWroteArea(h->tex, s, NULL, 1, at);
  texGpuWroteArea(h->tex, t, NULL, 1, at);
  if (cond == C_FENCE) execFenceSet(f, 1);
  Seen r;
  ask(h, &r);
  texRemove(h->tex, t, 0); texRemove(h->tex, s, 0);
  harness_destroy(h);
  free(h);
  return r;
}
static int cut_list(int cond, int how, int no_home, int neg) {
  Harness *hp = calloc(1, sizeof *hp);
  Cut *wp = calloc(1, sizeof *wp);
  CHECK(hp && wp, "memory");
  const Seen old = neg ? (Seen){0} : as_today(cond);
  harness_init(hp, 0);
  scene(hp);
  XnTmGame *g = xnTmGameCreate(&hp->mem, hp->tex, hp->exec, 64);
  CHECK(g, "no owner");
  const XnTmOps *o = g_xn_tm_ops;
  *wp = (Cut){.g = g, .h = hp, .cond = cond, .how = how, .no_home = no_home};
  make(g, &wp->id, &wp->tex);
  o->hold(g, &wp->id, 1); o->sync(g); o->let_go(g, &wp->id, 1);
  surface(hp, &wp->stex, &wp->s);
  o->surface(g, wp->s, VA, 3 * MEM_PAGE);
  sync_tex(hp);
  static uint64_t cell;
  cell = 0;
  ExecFence *f = execFence(hp->exec, &cell);
  if (cond == C_FENCE) execWait(hp->exec, 0, f, 1);
  pthread_t t, t2;
  CHECK(pthread_create(&t, NULL, cutter, wp) == 0 && (cond != C_SUBMITTER || pthread_create(&t2, NULL, submitter, wp) == 0), "pthread_create");
  const uint64_t t0 = now_ns();
  while (!atomic_load_explicit(&wp->done, memory_order_acquire) && now_ns() - t0 < (neg ? NEG_MS : LIMIT_MS) * 1000000ull) sleep_ms(1);
  const int hung = !atomic_load_explicit(&wp->done, memory_order_acquire);
  if (neg) return hung;
  if (hung) { printf("FAIL test_tm_home: cut list while %s: still waiting after %d ms\n", cut_name[cond], LIMIT_MS); fflush(stdout); _exit(1); }
  pthread_join(t, NULL);
  if (cond == C_SUBMITTER) pthread_join(t2, NULL);
  if (cond == C_FENCE) execFenceSet(f, 1);
  Seen now;
  ask(hp, &now);
  int bad = 0;
#define SHOW(x) (x)[0], (x)[1], (x)[2], (x)[3]
  // Behind a fence the draw has not run when its bytes are fetched, and waiting for it could last for ever: then the old engine's answer stays, never a worse one.
  static const uint8_t want[NPAGES] = {COPIED, DRAWN, DRAWN, BEFORE};
  const int r_ok = !memcmp(now.read, want, NPAGES) || (cond == C_FENCE && !memcmp(now.read, old.read, NPAGES));
  const int m_ok = !memcmp(now.mem, want, NPAGES) || (cond == C_FENCE && !memcmp(now.mem, old.mem, NPAGES));
  // The surface's pixels may be lost in the last way, but never the copy.
  const int kept = now.read[0] == COPIED && now.mem[0] == COPIED && now.mem[3] == BEFORE;
  bad = (how == H_UNREADABLE ? !kept : !r_ok || !m_ok) || atomic_load(&hp->dev.faults);
  printf("%s cut list while %s%s: the second piece read %02x %02x %02x %02x (today %02x %02x %02x %02x), memory then %02x %02x %02x %02x (today %02x %02x %02x %02x), %u faults\n",
         bad ? no_home ? "caught" : "FAIL" : "ok", cut_name[cond], no_home ? ", nothing brought home" : how_name[how], SHOW(now.read), SHOW(old.read), SHOW(now.mem), SHOW(old.mem), atomic_load(&hp->dev.faults));
  o->give(g, wp->id);
  texRemove(hp->tex, wp->s, 0);
  execDrain(hp->exec);
  m_saw_jobs = NULL; m_saw_ops = NULL;
  xnTmGameDestroy(g);
  harness_destroy(hp);
  free(hp); free(wp);
  return bad;
}
// The surface is drawn, and then the CPU writes into some of its pages: the old engine brings those home at the access, and the surface
// no longer has them newer. What reads the texture next must not have the surface write there again: by then a copy may be queued to the
// same memory. texRevive looks for parts that a surface has newer, and finds none there.
static void after_cpu(int pages, int gone, int new_owner, uint32_t out[NPAGES]) {   // `pages`: a bit for each page the CPU writes; gone: then the surface is removed
  Harness *h = calloc(1, sizeof *h);
  CHECK(h, "memory");
  harness_init(h, 0);
  texSetRun(h->tex, run_and_count, h);
  XnTmGame *g = new_owner ? xnTmGameCreate(&h->mem, h->tex, h->exec, 64) : NULL;
  const XnTmOps *o = g_xn_tm_ops;
  uint32_t id = 0, tex, stex; TexId s = 0, t = 0;
  if (g) {
    make(g, &id, &tex);
    o->hold(g, &id, 1); o->sync(g); o->let_go(g, &id, 1);
  } else {
    const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
    const ExecTextureDesc td = {70, 2, 256, 256, 1, 1, 1, 1, 1};
    CHECK(texAdd(h->tex, &d, VA, execTexture(h->exec, &td), 0, 0, &t) == TEX_OK, "today's texture");
  }
  surface(h, &stex, &s);
  if (g) o->surface(g, s, VA, 3 * MEM_PAGE);
  sync_tex(h);
  a_list(h->exec, 0);
  texGpuWroteArea(h->tex, s, NULL, 1, 0);
  if (g) o->surface_wrote(g, EXEC_MAINT_QUEUE, s, 0);
  for (uint32_t p = 0; p < 3; p++) if (pages >> p & 1) {
    CHECK(memHostBegin(&h->mem, VA + p * MEM_PAGE, MEM_PAGE, MEM_W, NULL), "the CPU's access");
    memHostEnd(&h->mem, VA + p * MEM_PAGE, MEM_PAGE);
    ((uint8_t *)h->mem.page_data)[p * MEM_PAGE] ^= 1;
  }
  // A copy to the same bytes, in a queue that stands: what comes home now may land behind it.
  static uint64_t cell; cell = 0;
  ExecFence *f = execFence(h->exec, &cell);
  execWait(h->exec, 1, f, 1);
  a_list(h->exec, 1);
  if (g) o->wrote(g, 1, VA, 3 * MEM_PAGE, XN_TM_W_RAW, execArrivalEpoch(h->exec));
  if (gone) texRemove(h->tex, s, 0);
  for (int p = 0; p < NPAGES; p++) atomic_store(&back_on[p], 0);
  if (g) o->home(g, id, UINT32_MAX); else texRevive(h->tex, t);
  if (g) {
    XnTmGameStats gs;
    xnTmGameStatsGet(g, &gs);
    const uint32_t cpu = 4 * (uint32_t)__builtin_popcount((unsigned)pages);
    CHECK(gs.homed == 12 - cpu && gs.behind_write == 12 - cpu && gs.home_skipped == cpu && gs.skipped_behind_write == cpu, "pages %x: %llu home, %llu of them behind a write, %llu skipped, %llu behind a write",
          pages, (unsigned long long)gs.homed, (unsigned long long)gs.behind_write, (unsigned long long)gs.home_skipped, (unsigned long long)gs.skipped_behind_write);
  }
  if (g && pages != 7) {   // something came home: the surface lies on the first three pages; what the line for a long wait says
    const XnHomeWait *w = &g_xn_home_wait;
    CHECK(!w->on && w->jobs && w->ticket && w->width == 1024 && w->height == 48 && w->take_ns + w->end_ns, "the wait says %ux%u, %u jobs, ticket %llu, %llu ns until it ended, on %d", w->width, w->height, w->jobs, (unsigned long long)w->ticket, (unsigned long long)w->end_ns, w->on);
  }
  execFenceSet(f, 1);
  for (int p = 0; p < NPAGES; p++) out[p] = atomic_load(&back_on[p]);
  CHECK(!texExportGpuRawRange(h->tex, VA, NPAGES * MEM_PAGE, NULL, 0), "the surface still counts as the newest");
  if (g) o->give(g, id); else texRemove(h->tex, t, 0);
  if (!gone) texRemove(h->tex, s, 0);
  execDrain(h->exec);
  if (g) xnTmGameDestroy(g);
  harness_destroy(h);
  free(h);
}
static int cpu_pages(int pages, int gone) {
  uint32_t now[NPAGES], old[NPAGES];
  after_cpu(pages, gone, 0, old); after_cpu(pages, gone, 1, now);
  int bad = 0;
  for (int p = 0; p < NPAGES; p++) bad |= (!gone && (now[p] != 0) != (p < 3 && !(pages >> p & 1))) || (!now[p] && old[p] && !(pages >> p & 1)) || (now[p] && !old[p]);
  printf("%s drawn, then the CPU writes pages %x%s: conversions for the next reader %u %u %u %u (today %u %u %u %u)\n", bad ? "FAIL" : "ok", pages, gone ? ", then it is removed" : "", SHOW(now), SHOW(old));
  return bad;
}
// the report of a ticket that has ended, on another thread and so at any time
// The surface is drawn, the bytes come home for the texture, and the report of that draw arrives before the conversion or after it: no news.
// `later`: the surface was drawn once more meanwhile. That one does count, also if the first to tell of it is its report (a store through a
// row that nobody named at the submit): the texture is behind until those bytes come home, and then shows them.
// `blind`: every report counts, as before: the surface claims again what is home. The texture must take the bytes from memory all the same.
enum { L_NONE, L_MARKED, L_UNNAMED, L_N };
static void ended_report(Harness *h, XnTmGame *g, TexId s, uint64_t ticket, int blind) {   // as gfxMarkGpuWroteEnded
  int news;
  if ((news = texGpuWroteEnded(h->tex, s, NULL, 3, execTicketArrivalHi(h->exec, ticket), blind ? UINT64_MAX : ticket))) g_xn_tm_ops->surface_wrote(g, XN_TM_Q_ENDED, s, execTicketArrivalHi(h->exec, ticket));
  if (!news) g_xn_tm_ops->no_news(g, s);
}
static uint64_t draw(Harness *h, XnTmGame *g, TexId s, uint32_t stex, int v, int mark) {   // returns the ticket, which has ended
  fill(h, DRAWN_AT, 3, v);
  CHECK(execSubmit(h->exec, 0, drawing(stex, 0, 0, 1)) != 0, "execSubmit");
  if (mark) {
    const uint64_t at = execArrivalEpoch(h->exec);
    texGpuWroteArea(h->tex, s, NULL, 1, at);
    g_xn_tm_ops->surface_wrote(g, EXEC_MAINT_QUEUE, s, at);
  }
  execDrain(h->exec);
  return execEnded(h->exec);
}
static int late_report(int after, int later, int blind) {
  enum { AGAIN = 0x28 };
  Harness *h = calloc(1, sizeof *h);
  CHECK(h, "memory");
  harness_init(h, 0);
  scene(h);
  setenv("XNATIVE_MEMGATE", "1", 1);
  XnTmGame *g = xnTmGameCreate(&h->mem, h->tex, h->exec, 64);
  unsetenv("XNATIVE_MEMGATE");
  CHECK(g, "no owner");
  const XnTmOps *o = g_xn_tm_ops;
  uint32_t id = 0, tex, stex; TexId s = 0;
  make(g, &id, &tex);
  o->hold(g, &id, 1); o->sync(g);
  surface(h, &stex, &s);
  o->surface(g, s, VA, 3 * MEM_PAGE);
  sync_tex(h);
  const uint64_t first = draw(h, g, s, stex, DRAWN, 1);
  o->home(g, id, UINT32_MAX);
  const int home = !texSurfaceNewer(h->tex, VA, 3 * MEM_PAGE);
  if (after) { o->sync(g); execDrain(h->exec); }
  const uint64_t second = later ? draw(h, g, s, stex, AGAIN, later == L_MARKED) : 0;
  ended_report(h, g, s, first, blind);
  const int quiet = texSurfaceNewer(h->tex, VA, 3 * MEM_PAGE) == (later == L_MARKED);
  o->sync(g); execDrain(h->exec);
  const uint8_t was = bytes_of(tex)[0], end = bytes_of(tex)[3 * MEM_PAGE - 1];
  int counted = 1;
  uint8_t now = was;
  if (later) {
    ended_report(h, g, s, second, blind);
    counted = texSurfaceNewer(h->tex, VA, 3 * MEM_PAGE);
    o->home(g, id, UINT32_MAX); o->sync(g); execDrain(h->exec);
    now = bytes_of(tex)[0];
  }
  XnTmGameStats st;
  xnTmGameStatsGet(g, &st);
  const int noted = st.late_no_news == (uint64_t)(!after && !blind) && st.late_claims == (uint64_t)(!after && blind);
  const int shown = home && was == DRAWN && end == DRAWN && counted && now == (later ? AGAIN : DRAWN), bad = !noted || (blind ? !shown || quiet != (later == L_MARKED) : !shown || !quiet);
  static const char *const what[L_N] = {"", ", drawn again since", ", stored again since, known only at its end"};
  printf("%s a late report %s the conversion%s: home %d, no news %d, the texture shows %02x %02x; the later work counts %d, then it shows %02x; noted as no news %llu, as a claim %llu\n", bad ? "FAIL" : blind ? "ok, every report counts:" : "ok",
         after ? "after" : "before", what[later], home, quiet, was, end, counted, now, (unsigned long long)st.late_no_news, (unsigned long long)st.late_claims);
  o->let_go(g, &id, 1);
  o->give(g, id);
  texRemove(h->tex, s, 0);
  execDrain(h->exec);
  m_saw_jobs = NULL; m_saw_ops = NULL;
  xnTmGameDestroy(g);
  harness_destroy(h);
  free(h);
  return bad;
}
// Delay the device's writes, including the ticket end. The three faults let another user go first.
enum { V_BOOST, V_SUBMIT, V_READ, V_WRITE, V_REDRAW, V_UNMAP, V_FAIL, V_CANCEL, V_CHECK, V_COPY, V_BARRIER, V_DIFFER };
static const char *const view_name[] = {"boost", "submit", "read", "write", "redraw", "unmap", "failure", "cancel", "compare", "copy over", "barrier", "one bad byte"};
static struct {
  _Atomic int stopped, go, gone, started, done;
  _Atomic uint64_t ticket;
  int which, neg, delay;
  uint32_t n, handle, exported;
  ExecConvert pending[64];
  uint8_t read[16384];
} device;
static void pause_list(Mem *m, const ExecStream *s, uint32_t from, uint32_t to) {
  device.stopped = 1;
  while (!device.go) sleep_ms(1);
  saw_ops(m, s, from, to);
}
static void view_jobs(Mem *m, const ExecConvert *j, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (j[i].to_title) device.exported += j[i].bytes;
    if (device.delay && j[i].to_title) {
      CHECK(device.n < 64, "too many exports");
      device.pending[device.n++] = j[i];
    } else {
      saw_jobs(m, j + i, 1);
      if (device.which == V_DIFFER && j[i].to_title && j[i].va == VA && device.exported <= 3 * MEM_PAGE)
        m->page_data[0][7] ^= 1;
    }
  }
}
static int view_ticket(MockDev *d, uint64_t ticket) {
  if (device.n && !device.ticket) {
    device.ticket = ticket;
    if (!device.neg && device.which != V_CANCEL) return 1;
    // The device declined the submission, or said it was done before it wrote the bytes.
    execTicketEnded(d->e, ticket, 0, NULL, 0, 0);
    return device.which != V_CANCEL;
  }
  execTicketEnded(d->e, ticket, 0, NULL, 0, 0);
  return 1;
}
static void finish_view(Harness *h) {
  for (uint32_t i = 0; i < device.n; i++) {
    const ExecConvert *j = device.pending + i;
    for (uint64_t lo = j->va, end = lo + j->bytes, hi; lo < end; lo = hi) {
      const uint32_t pg = memGpuPageAt(&h->mem, lo);
      hi = (lo / MEM_PAGE + 1) * MEM_PAGE;
      if (hi > end) hi = end;
      if (pg != MEM_NONE) memcpy(h->mem.page_data[pg] + lo % MEM_PAGE, bytes_of(j->texture) + (lo - VA), hi - lo);
    }
  }
  if (!device.neg) execTicketEnded(h->exec, device.ticket, 0, NULL, 0, 0);
}
static void surface_gone(void *ctx, uint32_t handle, uint32_t stencil, uint64_t after) {
  (void)ctx; (void)stencil; (void)after;
  if (handle == device.handle) device.gone = 1;
}
static void *cpu_access(void *ctx) {
  Harness *h = ctx;
  device.started = 1;
  const int write = device.which == V_WRITE;
  CHECK(mock_mem_fault(&h->mem, 0, 0, write ? MEM_W : MEM_R, VA, sizeof device.read, 0), "CPU access");
  if (write) memset(h->mem.page_data[0], COPIED, sizeof device.read);
  else memcpy(device.read, h->mem.page_data[0], sizeof device.read);
  device.done = 1;
  return NULL;
}
static int async_view(int which, int neg) {
  alarm(8);
  Harness *h = calloc(1, sizeof *h);
  CHECK(h, "memory");
  harness_init(h, 1);
  scene(h);
  memset(&device, 0, sizeof device);
  device.which = which; device.neg = neg;
  XnTmGame *g = xnTmGameCreate(&h->mem, h->tex, h->exec, 64);
  CHECK(g, "no owner");
  const XnTmOps *o = g_xn_tm_ops;
  uint32_t id, tex, stex; TexId s;
  make(g, &id, &tex);
  surface(h, &stex, &s);
  o->surface(g, s, VA, 3 * MEM_PAGE);
  sync_tex(h);
  const uint64_t first = draw(h, g, s, stex, DRAWN, 1);
  uint8_t *want = malloc(SPAN);
  CHECK(want, "memory");
  for (uint32_t k = 0; k < 3 * MEM_PAGE; k++) bytes_of(stex)[k] = want[k] = (uint8_t)(k * 17 + k / 997);
  memset(want + 3 * MEM_PAGE, BEFORE, MEM_PAGE);
  device.handle = stex;
  texSetGone(h->tex, surface_gone, NULL);
  texSetRun(h->tex, run_and_count, h);
  back_jobs = 0;
  const int check = which == V_CHECK || which == V_DIFFER;
  const int fallback = which == V_COPY || which == V_BARRIER;
  g_xn_home_async = check ? 2 : 1;
  const int upload = which == V_BOOST || which == V_SUBMIT;
  const int batch = !neg && (which == V_READ || which == V_WRITE);
  device.delay = neg || (!upload && !check && !fallback);
  m_saw_jobs = view_jobs;
  m_take_ticket = view_ticket;
  if (upload) {
    // Keep both items in the queue until the boost has had a chance to move the reader.
    m_saw_ops = pause_list;
    a_list(h->exec, 1);
    while (!device.stopped) sleep_ms(1);
  }
  if (batch) { sleep_ms(ASLEEP_MS); execBatchBegin(h->exec); a_list(h->exec, 0); }
  if (which == V_BARRIER) o->barrier(g, id);
  else o->home(g, id, which == V_COPY ? XN_TM_COPY_OVER : 1);
  if (upload) {
    o->home(g, id, 1);
    if (which == V_BOOST) {
      const uint32_t words[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
      o->row(g, 7, 1, id);
      (void)o->name(g, words, 1);
      o->sync_words(g, words, 1);
      CHECK(execBoostMaintUploadForTex(h->exec, tex), "no upload to boost");
    } else {
      o->hold(g, &id, 1);
      o->sync(g);
    }
    CHECK(execSubmit(h->exec, 0, drawing(stex, tex, 2, 3)), "read the converted texture");
    if (which == V_SUBMIT) o->let_go(g, &id, 1);
    device.go = 1;
    execDrain(h->exec);
    CHECK(device.exported == 3 * MEM_PAGE, "the two views did not share the export");
    if (neg) finish_view(h);
    ended_report(h, g, s, first, 0);
    CHECK(!texSurfaceNewer(h->tex, VA, MEM_PAGE), "a late report reclaimed the bytes");
  } else if (!check && !fallback) {
    while (!device.ticket) sleep_ms(1);
    CHECK(device.n, "no export");
    if (neg) execDrain(h->exec);
    if (which == V_READ || which == V_WRITE) {
      pthread_t th;
      CHECK(!pthread_create(&th, NULL, cpu_access, h), "CPU thread");
      while (!device.started) sleep_ms(1);
      if (neg) { while (!device.done) sleep_ms(1); }
      else { sleep_ms(10); CHECK(!device.done, "CPU overtook pending export"); }
      finish_view(h);
      pthread_join(th, NULL);
      if (batch) execBatchEnd(h->exec);
      if (which == V_WRITE) memset(want, COPIED, sizeof device.read);
      else CHECK(!memcmp(want, device.read, sizeof device.read), "CPU read old bytes");
    } else if (which == V_UNMAP) {
      fill(h, 9, 1, COPIED);
      texRemove(h->tex, s, 0); s = 0;
      texRetire(h->tex, VA, 3 * MEM_PAGE);
      const ExecMap map = {.va = VA, .pages = 1};
      CHECK(execMapAsync(h->exec, &map, 1, NULL, 1, NULL, NULL), "unmap");
      if (!neg) {
        while (!h->hook_map_acquire_busy && !h->hook_mapped_entered) sleep_ms(1);
        CHECK(!device.gone && !h->hook_mapped_entered, "release or unmap overtook export");
        finish_view(h);
      }
      execDrain(h->exec);
      CHECK(device.gone && memGpuPageAt(&h->mem, VA) == MEM_NONE, "surface or page still held");
      const uint32_t pg = 9;
      CHECK(execMapSync(h->exec, &map, 1, &pg, 1), "reuse");
      if (neg) finish_view(h);
    } else if (which == V_REDRAW) {
      m_saw_ops = pause_list;
      fill(h, DRAWN_AT, 3, COPIED);
      CHECK(execSubmit(h->exec, 0, drawing(stex, 0, 0, 1)), "draw again");
      texGpuWroteArea(h->tex, s, NULL, 1, execArrivalEpoch(h->exec));
      o->surface_wrote(g, EXEC_MAINT_QUEUE, s, 0);
      finish_view(h);
      device.go = 1;
      execDrain(h->exec);
      CHECK(texSurfaceNewer(h->tex, VA, MEM_PAGE), "redraw lost");
      CHECK(!memcmp(want, h->mem.page_data, SPAN), "the first export changed");
      memset(want, COPIED, 3 * MEM_PAGE);
      device.delay = 0;
      o->home(g, id, 1);
    } else {
      if (which == V_FAIL) execTicketEnded(h->exec, device.ticket, EXEC_TICKET_END_RECOVERED, NULL, 0, 0);
      execDrain(h->exec);
      CHECK(texSurfaceNewer(h->tex, VA, MEM_PAGE) && h->mem.page_data[0][0] == BEFORE, "failed export counted");
      device.delay = 0;
      o->home(g, id, 1);
    }
  }
  execDrain(h->exec);
  CHECK((back_jobs != 0) == (check || fallback), "wrong number of synchronous exports");
  XnTmGameStats st;
  xnTmGameStatsGet(g, &st);
  if (check) CHECK(st.compared == 12 && !st.skipped && st.differing == (which == V_DIFFER), "visitor comparison");
  if (fallback) CHECK(!st.home_queued && st.homed == 12, "missing wait");
  if (upload) CHECK(st.home_queued == 1 && st.home_joined == 1, "missing second view");
  const int guest_wrong = memcmp(want, h->mem.page_data, SPAN) != 0;
  int wrong = guest_wrong;
  if (upload) {
    CHECK(!guest_wrong, "the export missed guest bytes");
    wrong = memcmp(want, bytes_of(tex), SPAN) != 0 || memcmp(want, h->mem.page_data[READ_AT], SPAN) != 0;
  }
  if (which == V_UNMAP) {
    if (neg) wrong = 0;   // The fault must damage the new page.
    for (uint32_t i = 0; i < MEM_PAGE; i++) wrong |= h->mem.page_data[9][i] != COPIED;
  }
  printf("%s view %s%s\n", wrong != neg ? "FAIL" : neg ? "caught" : "ok", view_name[which], neg ? " overtook the export" : "");
  m_saw_jobs = NULL; m_saw_ops = NULL; m_take_ticket = NULL;
  g_xn_home_async = 0;
  o->give(g, id);
  if (s) texRemove(h->tex, s, 0);
  execDrain(h->exec);
  xnTmGameDestroy(g);
  harness_destroy(h);
  free(want); free(h);
  alarm(120);
  return wrong != neg;
}
static void on_alarm(int s) {   // it stood still: say so and end; nobody has to stop it from outside
  (void)s;
  static const char m[] = "FAIL test_tm_home: stuck, ended by its own watchdog\n";
  (void)!write(1, m, sizeof m - 1);
  _exit(1);
}
#ifndef TM_HOME_MAIN
#define TM_HOME_MAIN main
#endif
int TM_HOME_MAIN(int argc, char **argv) {
  unsetenv("XNATIVE_HOME_ASYNC");
  g_xn_home_levels = 0;   // on by default; these cases describe the way without it
  signal(SIGALRM, on_alarm);
  alarm(120);
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    int missed = async_view(V_BOOST, 1);
    missed += async_view(V_WRITE, 1);
    missed += async_view(V_UNMAP, 1);
    missed += async_view(V_DIFFER, 0);
    if (!strstr(argv[0], "_neg")) return missed != 0;   // the remaining cases need the executor with its wake removed
    for (int p = 0; p < P_N; p++) for (int c = W_BATCH; c <= W_OTHER_BATCH; c++) {
      const int hung = one(p, c, 0, 1);
      printf("%s %s while %s: %s\n", hung ? "caught" : "FAIL", place_name[p], while_name[c], hung ? "hangs, as it must" : "came back although exec does not wake for it");
      missed += !hung;
    }
    for (int c = W_BATCH; c <= W_OTHER_BATCH; c++) {
      const int hung = one(P_VIEW, c, H_REFUSED, 1);
      printf("%s view while %s, visitor refused: %s\n", hung ? "caught" : "FAIL", while_name[c], hung ? "hangs, as it must" : "came back although exec does not wake for it");
      missed += !hung;
    }
    for (int c = 0; c < C_N; c++) {
      const int hung = cut_list(c, 0, 0, 1);
      printf("%s cut list while %s: %s\n", hung ? "caught" : "FAIL", cut_name[c], hung ? "hangs, as it must" : "came back although exec does not wake for it");
      missed += !hung;
    }
    printf("test_tm_home --neg: %d not caught\n", missed);
    fflush(stdout);
    _exit(missed != 0);
  }
  int bad = 0;
  xnTmCostOn();
  for (int p = 0; p < P_N; p++) for (int c = 0; c < W_N; c++) bad += one(p, c, 0, 0);
  for (int i = 0; i < V_DIFFER; i++) bad += async_view(i, 0);
  for (int how = H_REFUSED; how < H_N; how++) for (int c = 0; c < W_N; c++) bad += one(P_COMMAND, c, how, 0) + one(P_VIEW, c, how, 0);
  for (int c = 0; c < C_N; c++) for (int how = 0; how < H_N; how++) bad += cut_list(c, how, 0, 0);
  if (!cut_list(C_IDLE, 0, 1, 0)) { printf("FAIL test_tm_home: the content check does not see that nothing came home\n"); bad++; }
  for (int pages = 0; pages < 8; pages++) bad += cpu_pages(pages, 0) + cpu_pages(pages, 1);
  for (int after = 0; after < 2; after++) for (int later = 0; later < L_N; later++) bad += late_report(after, later, 0) + late_report(after, later, 1);
  // The counters of xn_tm_cost.h ran beside all of this. mem.m and the guard are stand-ins here: no protection call is made, see
  // "counted" in test_xn_tm_guard.m for those.
  char cost[2560];
  xnTmCostFormat(cost, sizeof cost, 1, NULL);
  static const char *const some[] = {" mark_armed=", " send=", " hold="};
  for (size_t i = 0; i < sizeof some / sizeof *some; i++) {
    const char *at = strstr(cost, some[i]);
    if (!at || !(strtod(at + strlen(some[i]), NULL) > 0)) { printf("FAIL test_tm_home: nothing counted for%s\n%s\n", some[i], cost); bad++; }
  }
  printf("test_tm_home: %d places, %d conditions each, %d refusals, %d cut lists, %d failed\n", P_N, W_N, 4 * W_N, C_N * H_N, bad);
  return bad != 0;
}
